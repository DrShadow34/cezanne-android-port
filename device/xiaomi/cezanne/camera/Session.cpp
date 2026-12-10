#define LOG_TAG "cezanne.camera.session"

#include "Session.h"

#include <aidl/android/hardware/camera/device/CameraBlob.h>
#include <aidl/android/hardware/camera/device/CameraBlobId.h>
#include <aidl/android/hardware/camera/device/ErrorCode.h>
#include <aidl/android/hardware/camera/device/NotifyMsg.h>
#include <android-base/properties.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/power/IPower.h>
#include <android/binder_manager.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <cros_gralloc_handle.h>
#include <dirent.h>
#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <sched.h>
#include <sys/system_properties.h>
#include <sync/sync.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <system/camera_metadata.h>
#include <ui/Rect.h>
#include <unistd.h>

#include <Exif.h>
#include <libyuv.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <utility>
#include <fcntl.h>

#include "Device.h"
#include "VendorTags.h"
#include "Jpeg.h"
#include "Torch.h"

namespace cezanne::camera {

using ::aidl::android::hardware::camera::device::BufferStatus;
using ::aidl::android::hardware::camera::device::CameraBlob;
using ::aidl::android::hardware::camera::device::CameraBlobId;
using ::aidl::android::hardware::camera::device::CaptureResult;
using ::aidl::android::hardware::camera::device::ErrorCode;
using ::aidl::android::hardware::camera::device::ErrorMsg;
using ::aidl::android::hardware::camera::device::NotifyMsg;
using ::aidl::android::hardware::camera::device::ShutterMsg;
using ::aidl::android::hardware::camera::device::StreamBuffer;
using ::aidl::android::hardware::graphics::common::BufferUsage;
using ::android::hardware::camera::common::helper::ExifUtils;

namespace {

constexpr uint32_t kCrosGrallocMagic = 0xABCDDCBA;
constexpr uintptr_t kIspKeyBase = 0x1000;  /* GPU image keys of the ISP buffers */
constexpr int kSettleFrames = 8;            /* "searching" after a start */
/*
 * Between a frame's last row and the kernel's timestamp, as the gyroscope's
 * clock has it: video stabilisation's fit (Eis.cpp) put the middle of a
 * frame 50 ms before the timestamp, with half the readout (14 ms) and half
 * of that evening's exposures (17 ms) the rest is this. An estimate.
 */
constexpr int64_t kStampLatencyNs = 19000000;

uint32_t align(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

uint8_t getU8(const HalMetadata& m, uint32_t tag, uint8_t def) {
    camera_metadata_ro_entry e = m.find(tag);
    return e.count ? e.data.u8[0] : def;
}

void syncDmabuf(int fd, uint64_t flags) {
    struct dma_buf_sync s = {flags};
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

const cros_gralloc_handle* crosHandle(buffer_handle_t h) {
    auto ch = reinterpret_cast<const cros_gralloc_handle*>(h);
    if (!h || ch->magic != kCrosGrallocMagic) return nullptr;
    return ch;
}

}  // namespace

Session::Session(Device* device, std::shared_ptr<ICameraDeviceCallback> callback)
    : mDevice(device), mCallback(std::move(callback)) {}

Session::~Session() {
    for (auto& m : mRawMaps)
        if (m.first) munmap(m.first, m.second);
    close();
}

Status Session::initialize() {
    static const czcam_callbacks cb = {&Session::onComplete};
    mCam = czcam_open(mDevice->engineIndex(), &cb, this);
    if (!mCam) {
        ALOGE("camera %d busy or gone", mDevice->engineIndex());
        return Status::CAMERA_IN_USE;
    }
    mRequestThread = std::thread([this] { requestLoop(); });
    mResultThread = std::thread([this] { resultLoop(); });
    mSendThread = std::thread([this] { sendLoop(); });
    return Status::OK;
}

bool Session::closed() {
    std::lock_guard<std::mutex> l(mLock);
    return mClosed;
}

void Session::onComplete(void* user, uint64_t cookie, int status, int buffer,
                         const czcam_result* r) {
    Session* s = static_cast<Session*>(user);
    Done d = {cookie, status, buffer, {}};
    if (r) d.result = *r;
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
    {
        std::lock_guard<std::mutex> l(s->mLock);
        d.gapNs = now - s->mLastDoneNs;
        s->mLastDoneNs = now;
        s->mDone.push_back(d);
    }
    s->mResultCv.notify_all();
}

/* ---- AIDL ---- */

ndk::ScopedAStatus Session::close() {
    {
        std::unique_lock<std::mutex> l(mLock);
        if (mClosed) return ndk::ScopedAStatus::ok();
        mClosed = true;
    }
    flush();
    stopThreads();
    placeThreads(false);
    {
        std::unique_lock<std::mutex> l(mLock);
        stopEngineLocked(l);
        freeBuffersLocked(nullptr);
    }
    czcam_close(mCam);
    mCam = nullptr;
    mDevice->sessionClosed(this);
    ALOGI("session closed");
    return ndk::ScopedAStatus::ok();
}

void Session::stopThreads() {
    {
        std::lock_guard<std::mutex> l(mLock);
        mStopping = true;
    }
    mRequestCv.notify_all();
    mResultCv.notify_all();
    if (mRequestThread.joinable()) mRequestThread.join();
    if (mResultThread.joinable()) mResultThread.join();
    {
        std::lock_guard<std::mutex> l(mSendLock);
        mSendStop = true;
    }
    mSendCv.notify_all();
    if (mSendThread.joinable()) mSendThread.join();
}

/*
 * At 60 and 120 fps a frame has 16 or 8 ms. The scheduler keeps the
 * software ISP's worker (and our frame thread) on a little core at a low
 * clock, their load being short bursts: its statistics pass alone took
 * 11-17 ms there, 3 ms on a big core. So for such a stream every thread
 * of the process (libcamera's are not ours to name) goes to the cores of
 * the highest capacity, and back to all of them with the next ordinary one.
 */
void Session::placeThreads(bool big) {
    if (big == mOnBig) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    long best = 0;
    long capacity[CPU_SETSIZE] = {};
    int cpus = 0;
    for (; cpus < 64; cpus++) {
        char path[64];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpus);
        FILE* f = fopen(path, "re");
        if (!f) break;
        if (fscanf(f, "%ld", &capacity[cpus]) != 1) capacity[cpus] = 0;
        fclose(f);
        best = std::max(best, capacity[cpus]);
    }
    if (!cpus) return;
    for (int i = 0; i < cpus; i++)
        if (!big || capacity[i] == best) CPU_SET(i, &set);
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    int n = 0, failed = 0;
    while (dirent* e = readdir(d)) {
        const int tid = atoi(e->d_name);
        if (tid <= 0) continue;
        n++;
        if (sched_setaffinity(tid, sizeof(set), &set)) failed++;
    }
    closedir(d);
    mOnBig = big;
    ALOGI("%d threads on %s cores (%d refused)", n, big ? "the big" : "all", failed);

    /*
     * And the power HAL's camera mode (powerhint.json: the GPU at its
     * highest clock, the big cores not below the middle): the GPU's
     * governor leaves it at the lowest for this load, where the debayer
     * and our scaling passes of a frame take 12 ms instead of 6.
     */
    using ::aidl::android::hardware::power::IPower;
    using ::aidl::android::hardware::power::Mode;
    const std::string name = std::string(IPower::descriptor) + "/default";
    std::shared_ptr<IPower> power =
            IPower::fromBinder(ndk::SpAIBinder(AServiceManager_checkService(name.c_str())));
    if (!power || !power->setMode(Mode::CAMERA_STREAMING_HIGH, big).isOk())
        ALOGW("no power HAL camera mode");
}

void Session::send(Outgoing o) {
    {
        std::lock_guard<std::mutex> l(mSendLock);
        mSend.push_back(std::move(o));
    }
    mSendCv.notify_one();
}

/* what is queued goes out even when stopping */
void Session::sendLoop() {
    std::unique_lock<std::mutex> l(mSendLock);
    while (true) {
        mSendCv.wait(l, [this] { return mSendStop || !mSend.empty(); });
        if (mSend.empty()) break;
        Outgoing o = std::move(mSend.front());
        mSend.pop_front();
        mSending = true;
        l.unlock();
        if (o.fence >= 0) {
            sync_wait(o.fence, 1000);
            ::close(o.fence);
        }
        if (o.ispBuffer >= 0) {
            czcam_release(mCam, o.ispBuffer);
            {
                std::lock_guard<std::mutex> g(mLock);
                if (o.engineEpoch == mEngineEpoch) mEngineSlots++;
            }
            mRequestCv.notify_all();
        }
        if (!o.msgs.empty()) mCallback->notify(o.msgs);
        if (!o.results.empty()) mCallback->processCaptureResult(o.results);
        l.lock();
        mSending = false;
        if (mSend.empty()) mSendIdleCv.notify_all();
    }
}

void Session::drainSend() {
    std::unique_lock<std::mutex> l(mSendLock);
    mSendIdleCv.wait_for(l, std::chrono::seconds(3),
                         [this] { return mSend.empty() && !mSending; });
}

/* engine stopped: queued requests come back cancelled through the result thread */
void Session::stopEngineLocked(std::unique_lock<std::mutex>& l) {
    if (!mStreaming) return;
    mStreaming = false;
    l.unlock();
    mEis.stop();
    czcam_stop(mCam);
    /* frames still with the sender give their ISP buffers back first */
    drainSend();
    l.lock();
    mEngineEpoch++;
    /* the result thread may be gone (close): fail what is left here */
    while (!mDone.empty()) {
        Done d = mDone.front();
        mDone.pop_front();
        auto it = mInflight.find(d.cookie);
        if (it == mInflight.end()) continue;
        Request r = std::move(it->second);
        mInflight.erase(it);
        if (d.buffer >= 0) czcam_release(mCam, d.buffer);
        l.unlock();
        failRequest(r);
        l.lock();
    }
    mEngineSlots = mIsp.buffer_count;
    mBarrier = false;
}

ndk::ScopedAStatus Session::configureStreams(const StreamConfiguration& cfg,
                                             std::vector<HalStream>* out) {
    Status st = mDevice->validate(cfg);
    if (st != Status::OK) {
        ALOGE("configureStreams: unsupported combination");
        return fromStatus(st);
    }
    std::unique_lock<std::mutex> l(mLock);
    if (mClosed) return fromStatus(Status::INTERNAL_ERROR);
    if (!mQueue.empty() || !mInflight.empty()) {
        ALOGE("configureStreams with requests in flight");
        return fromStatus(Status::INTERNAL_ERROR);
    }
    stopEngineLocked(l);

    /*
     * One ISP output for all streams: the sensor field at the size the
     * largest stream needs (each stream is a centred crop of the field
     * with its own aspect), the full field when a JPEG is configured.
     */
    const int W = mDevice->info().max_size[0];
    int H = mDevice->info().max_size[1];
    /*
     * 60 fps (the session parameters' frame rate range) is the sensor's
     * fast mode: the field's middle rows, for streams up to 1080p (no RAW:
     * that is the whole frame); 120 fps its second one, the whole field
     * at a quarter of the pixels. Anything else at "60" runs at 30.
     */
    int wantFast = 0;
    bool wantTele = false;
    bool burstOnly = false;
    int sessionFps = 0;
    const bool highSpeed =
            cfg.operationMode ==
            ::aidl::android::hardware::camera::device::StreamConfigurationMode::
                    CONSTRAINED_HIGH_SPEED_MODE;
    {
        HalMetadata params;
        if (fromAidl(cfg.sessionParams, &params)) {
            camera_metadata_ro_entry e = std::as_const(params).find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
            if (e.count >= 2) sessionFps = e.data.i32[1];
            wantFast = mDevice->fastLevel(sessionFps);
            e = std::as_const(params).find(kTagIspZoom2);
            wantTele = mDevice->hasTele() && e.count && e.data.i32[0] != 0;
        }
        /* a constrained high-speed session: 240 fps unless its parameters say less */
        if (highSpeed) wantFast = mDevice->highSpeedLevel(sessionFps);
        for (const auto& s : cfg.streams) {
            if (s.format == PixelFormat::RAW16) {
                wantFast = 0;
            } else if (!mDevice->fastFits(s.width, s.height)) {
                /* up to 4K the 60 fps mode still (ISP at the stream's size, see below) */
                /* (a JPEG of that size too: Google Camera's snapshot stream while
                 * it records 4K, which had its "60" recorded at 30) */
                if (wantFast >= 1 && !highSpeed &&
                    mDevice->burstOnlyFits(s.width, s.height)) {
                    wantFast = 1;
                    burstOnly = true;
                } else {
                    wantFast = 0;
                }
            }
        }
        if (!wantFast) burstOnly = false;
    }
    /*
     * The ISP's largest output in the sensor mode, and the part of the
     * active array it shows: all of it, the middle rows (fast), all of it
     * at half the samples (fast2), the middle 3840x2160 (fast3: twice its
     * 1920x1080 frame).
     */
    const auto& in = mDevice->info();
    int modeW = W, modeH = H;
    int fieldX = 0, fieldY = 0, fieldW = W, fieldH = H;
    /*
     * "2x": the middle of the sensor's full-resolution frame, for photo
     * sessions (15.6 fps: not for an encoder), not with a raw or a 64 MP
     * stream. The field is that middle, in the active array's pixels.
     */
    for (const auto& s : cfg.streams)
        if ((static_cast<int64_t>(s.usage) & static_cast<int64_t>(BufferUsage::VIDEO_ENCODER)) ||
            s.format == PixelFormat::RAW16 || (s.format == PixelFormat::BLOB && s.width > W))
            wantTele = false;
    if (wantFast || highSpeed) wantTele = false;
    if (wantTele) {
        modeW = in.tele_size[0];
        modeH = in.tele_size[1];
        fieldW = in.tele_raw_size[0] / 2;
        fieldH = in.tele_raw_size[1] / 2;
        fieldX = (in.raw_size[0] - fieldW) / 2;
        fieldY = (in.raw_size[1] - fieldH) / 2;
    } else if (wantFast == 1) {
        modeH = fieldH = in.fast_size[1];
        fieldY = (H - fieldH) / 2;
    } else if (wantFast == 2) {
        modeW = in.fast2_size[0];
        modeH = in.fast2_size[1];
    } else if (wantFast == 3) {
        modeW = in.fast3_size[0];
        modeH = in.fast3_size[1];
        fieldW = std::min(W, 2 * in.fast3_raw_size[0]);
        fieldH = std::min(H, 2 * in.fast3_raw_size[1]);
        fieldX = (in.raw_size[0] - 2 * in.fast3_raw_size[0]) / 2;
        fieldY = (in.raw_size[1] - 2 * in.fast3_raw_size[1]) / 2;
    }
    double scale = 0.0;
    for (const auto& s : cfg.streams) {
        if (s.format == PixelFormat::BLOB && !wantFast) scale = 1.0;
        /* a raw stream is the sensor's frame whatever the ISP's size */
        if (s.format == PixelFormat::RAW16) continue;
        scale = std::max({scale, double(s.width) / modeW, double(s.height) / modeH});
    }
    scale = std::min(scale, 1.0);
    int w = std::min(modeW, int(align(uint32_t(std::ceil(modeW * scale)), 4)));
    int h = std::min(modeH, int(align(uint32_t(std::ceil(modeH * scale)), 2)));
    if (scale <= 0.5 && wantFast < 2) {
        /*
         * Not below half the sensor's frame: there the ISP bins 2x2 (every
         * sample used) and our scaling passes filter the rest; asked for
         * less, it picks one sample in several (grain, jagged edges: the
         * preview of 1080p video and below).
         */
        w = modeW / 2;
        h = modeH / 2;
    }
    bool wantRaw = false, wantFull = false;
    for (const auto& s : cfg.streams) {
        wantRaw |= s.format == PixelFormat::RAW16;
        wantFull |= s.format == PixelFormat::BLOB && s.width > W;
    }
    if (wantRaw && scale > 0.5) {
        /* the raw frame is the full field: the ISP runs on all of it too */
        w = modeW;
        h = modeH;
    }
    /*
     * (Small streams next to a raw one, Google Camera's viewfinder: 640x480
     * twice with the 16 MP raw frames its pictures are made of. The ISP at
     * half the frame then, as without the raw stream: at the full size it
     * delivered 12.6 frames a second, every second or third of the sensor's
     * lost, and the application complained about each result's timestamp.)
     */
    /* at 60 / 120 fps four are in flight most of the time, and a sensor frame
     * that finds none free is lost */
    int engineBuffers = wantFast ? CZCAM_MAX_BUFFERS : kEngineBuffers;
    if (wantFull) {
        /* the sensor's 64 MP mode for the whole session (7.8 fps); a frame is 128 MB
         * raw and twice that processed: two in the engine */
        w = mDevice->info().full_size[0];
        h = mDevice->info().full_size[1];
        engineBuffers = 2;
    }
    czcam_want_raw(mCam, wantRaw);
    czcam_want_fast(mCam, wantFast);
    czcam_want_tele(mCam, wantTele);
    /*
     * Every frame through the ISP, at 3840x2160 too: with the tone curve
     * from a table the GPU takes 9 ms for such a frame and the HEVC
     * encoder has MIUI's settings for the size (110 a second), so 4K at 60
     * is recorded as it comes. vendor.cezanne.camera.live_every 2 brings
     * back every other frame for the sizes above 1080p (bursts took all).
     */
    czcam_live_every(mCam, burstOnly ? android::base::GetIntProperty(
                                               "vendor.cezanne.camera.live_every", 1, 1, 4)
                                     : 1);
    czcam_stream isp;
    int ret = czcam_configure(mCam, w, h, engineBuffers, &isp);
    if (ret) {
        ALOGE("engine configure %dx%d: %d", w, h, ret);
        mConfigured = false;
        return fromStatus(Status::INTERNAL_ERROR);
    }
    mIsp = isp;
    mFast = wantFast;
    mBurstOnly = burstOnly;
    mHighSpeed = highSpeed;
    mFrameNs = wantFast == 3   ? kFast3FrameDurationNs
               : wantFast == 2 ? kFast2FrameDurationNs
               : wantFast    ? kFastFrameDurationNs
               : wantTele    ? 64100000 /* the 2x mode's 15.6 fps */
                             : kFrameDurationNs;
    mFieldX = fieldX;
    mFieldY = fieldY;
    mFieldW = fieldW;
    mFieldH = fieldH;
    mFaces.reset();
    for (auto& m : mRawMaps)
        if (m.first) munmap(m.first, m.second);
    mRawMaps.clear();
    mRaw = {};
    if (wantRaw && czcam_raw_stream(mCam, &mRaw)) {
        ALOGE("the engine has no raw stream");
        mConfigured = false;
        return fromStatus(Status::INTERNAL_ERROR);
    }
    mIspGeneration++;
    mEngineSlots = isp.buffer_count;
    mConfigured = true;
    ALOGI("configured %zu streams, ISP %dx%d (%d buffers)%s", cfg.streams.size(), isp.width,
          isp.height, isp.buffer_count,
          highSpeed       ? (wantFast == 3 ? ", high speed, 240 fps mode"
                             : wantFast == 2 ? ", high speed, 120 fps mode"
                                             : ", high speed, 60 fps mode")
          : wantFast == 3 ? ", 240 fps mode"
          : wantFast == 2 ? ", 120 fps mode"
          : wantFast      ? ", 60 fps mode"
          : wantTele      ? ", 2x mode"
          : sessionFps > 30 ? ", more than 30 fps asked: streams too large"
                            : "");

    std::set<int32_t> keep;
    std::map<int32_t, StreamInfo> streams;
    out->clear();
    for (const auto& s : cfg.streams) {
        HalStream hs;
        hs.id = s.id;
        hs.overrideFormat = s.format;
        hs.overrideDataSpace = s.dataSpace;
        int64_t usage = static_cast<int64_t>(BufferUsage::CPU_WRITE_OFTEN);
        if (s.format == PixelFormat::IMPLEMENTATION_DEFINED) {
            /* the GPU writes RGBA (minigbm would pick NV12 for camera usage);
             * a video encoder gets YUV: the software one converts RGBA with a
             * plain C loop, slower than the camera's 30 fps at 1080p */
            hs.overrideFormat = (static_cast<int64_t>(s.usage) &
                                 static_cast<int64_t>(BufferUsage::VIDEO_ENCODER))
                                        ? PixelFormat::YCBCR_420_888
                                        : PixelFormat::RGBA_8888;
        }
        /*
         * What the frames for an encoder are: libyuv's RGB -> YUV, BT.601 limited
         * range. The encoder's surface comes with the encoder's own default (BT.709,
         * from 3840 wide BT.2020), which players then show with the wrong colours.
         */
        if (hs.overrideFormat == PixelFormat::YCBCR_420_888 &&
            s.format == PixelFormat::IMPLEMENTATION_DEFINED)
            hs.overrideDataSpace = aidl::android::hardware::graphics::common::Dataspace::BT601_625;
        if (hs.overrideFormat == PixelFormat::RGBA_8888 ||
            hs.overrideFormat == PixelFormat::RGBX_8888)
            usage |= static_cast<int64_t>(BufferUsage::GPU_RENDER_TARGET);
        hs.producerUsage = static_cast<BufferUsage>(usage);
        hs.consumerUsage = static_cast<BufferUsage>(0);
        hs.maxBuffers = highSpeed ? kHighSpeedMaxBuffers : kMaxInflight;
        hs.supportOffline = false;
        out->push_back(hs);
        streams[s.id] = {s, hs.overrideFormat};
        keep.insert(s.id);
        ALOGI("  stream %d: %dx%d format 0x%x -> 0x%x usage 0x%llx dataspace 0x%x -> 0x%x", s.id,
              s.width, s.height, static_cast<int>(s.format), static_cast<int>(hs.overrideFormat),
              static_cast<long long>(s.usage), static_cast<int>(s.dataSpace),
              static_cast<int>(hs.overrideDataSpace));
    }
    freeBuffersLocked(&keep);
    mStreams = std::move(streams);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::constructDefaultRequestSettings(RequestTemplate type,
                                                            AidlMetadata* out) {
    HalMetadata m;
    Status st = mDevice->defaultSettings(type, &m);
    if (st != Status::OK) return fromStatus(st);
    const camera_metadata_t* raw = m.getAndLock();
    toAidl(raw, out);
    m.unlock(raw);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::flush() {
    std::unique_lock<std::mutex> l(mLock);
    mFlushing = true;
    /* what the engine has finishes normally (a few frames) */
    /* ... or two long exposures: the one asked for and the one the sensor started after it */
    mIdleCv.wait_for(l, std::chrono::seconds(3) + std::chrono::microseconds(
                                                          2 * std::max<int64_t>(mSentExposureUs, 0)),
                     [this] { return mInflight.empty(); });
    std::deque<Request> queued;
    queued.swap(mQueue);
    mFlushing = false;
    l.unlock();
    for (auto& r : queued) failRequest(r);
    mRequestCv.notify_all();
    /* the framework has every result when flush() returns */
    drainSend();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::getCaptureRequestMetadataQueue(
        MQDescriptor<int8_t, SynchronizedReadWrite>* out) {
    /* no FMQ: the framework sends settings / takes results inline */
    *out = {};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::getCaptureResultMetadataQueue(
        MQDescriptor<int8_t, SynchronizedReadWrite>* out) {
    *out = {};
    return ndk::ScopedAStatus::ok();
}

/*
 * The session key is the frame rate range: crossing 30 fps is another
 * sensor mode (CameraX only puts the range into its requests, so the
 * first one with 60 gets here).
 */
ndk::ScopedAStatus Session::isReconfigurationRequired(const AidlMetadata& oldParams,
                                                      const AidlMetadata& newParams, bool* out) {
    auto fast = [this](const AidlMetadata& in) {
        HalMetadata m;
        if (!fromAidl(in, &m)) return 0;
        camera_metadata_ro_entry e = std::as_const(m).find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
        const int fps = e.count >= 2 ? e.data.i32[1] : 0;
        return mHighSpeed ? mDevice->highSpeedLevel(fps) : mDevice->fastLevel(fps);
    };
    auto tele = [](const AidlMetadata& in) {
        HalMetadata m;
        if (!fromAidl(in, &m)) return 0;
        camera_metadata_ro_entry e = std::as_const(m).find(kTagIspZoom2);
        return e.count && e.data.i32[0] != 0 ? 1 : 0;
    };
    *out = fast(oldParams) != fast(newParams) || tele(oldParams) != tele(newParams);
    ALOGI("session parameters: fast %d -> %d, 2x %d -> %d: %s", fast(oldParams), fast(newParams),
          tele(oldParams), tele(newParams), *out ? "configure again" : "as it is");
    return ndk::ScopedAStatus::ok();
}

Status Session::importBuffer(int32_t streamId, int64_t bufferId,
                             const ::aidl::android::hardware::common::NativeHandle& nh,
                             buffer_handle_t* out) {
    auto key = std::make_pair(streamId, bufferId);
    const bool empty = nh.fds.empty() && nh.ints.empty();
    auto it = mBuffers.find(key);
    if (!empty) {
        if (it != mBuffers.end()) {
            mForget.push_back(reinterpret_cast<uintptr_t>(it->second));
            mImporter.freeBuffer(it->second);
            mBuffers.erase(it);
        }
        native_handle_t* h = ::android::makeFromAidl(nh);
        buffer_handle_t imported = h;
        mImporter.importBuffer(imported);
        native_handle_delete(h);
        if (!imported) {
            ALOGE("stream %d buffer %lld: import failed", streamId, (long long)bufferId);
            return Status::INTERNAL_ERROR;
        }
        mBuffers[key] = imported;
        *out = imported;
        return Status::OK;
    }
    if (it == mBuffers.end()) {
        ALOGE("stream %d buffer %lld: unknown", streamId, (long long)bufferId);
        return Status::ILLEGAL_ARGUMENT;
    }
    *out = it->second;
    return Status::OK;
}

void Session::freeBuffersLocked(const std::set<int32_t>* keep) {
    for (auto it = mBuffers.begin(); it != mBuffers.end();) {
        if (keep && keep->count(it->first.first)) {
            ++it;
            continue;
        }
        mForget.push_back(reinterpret_cast<uintptr_t>(it->second));
        mImporter.freeBuffer(it->second);
        it = mBuffers.erase(it);
    }
}

ndk::ScopedAStatus Session::processCaptureRequest(const std::vector<CaptureRequest>& requests,
                                                  const std::vector<BufferCache>& cachesToRemove,
                                                  int32_t* count) {
    *count = 0;
    std::unique_lock<std::mutex> l(mLock);
    if (mClosed) return fromStatus(Status::INTERNAL_ERROR);
    if (!mConfigured) return fromStatus(Status::INTERNAL_ERROR);

    for (const auto& c : cachesToRemove) {
        auto it = mBuffers.find({c.streamId, c.bufferId});
        if (it == mBuffers.end()) continue;
        mForget.push_back(reinterpret_cast<uintptr_t>(it->second));
        mImporter.freeBuffer(it->second);
        mBuffers.erase(it);
    }

    for (const auto& req : requests) {
        Request r;
        r.frame = req.frameNumber;
        if (req.fmqSettingsSize > 0) {
            ALOGE("frame %d: settings in an FMQ we never offered", r.frame);
            return fromStatus(Status::ILLEGAL_ARGUMENT);
        }
        if (!req.settings.metadata.empty()) {
            if (!fromAidl(req.settings, &r.settings)) {
                ALOGE("frame %d: bad settings", r.frame);
                return fromStatus(Status::ILLEGAL_ARGUMENT);
            }
            mLastSettings = r.settings;
        } else {
            if (mLastSettings.isEmpty()) {
                ALOGE("frame %d: no settings", r.frame);
                return fromStatus(Status::ILLEGAL_ARGUMENT);
            }
            r.settings = mLastSettings;
        }
        if (req.inputBuffer.streamId != -1) return fromStatus(Status::ILLEGAL_ARGUMENT);
        if (req.outputBuffers.empty()) return fromStatus(Status::ILLEGAL_ARGUMENT);
        for (const auto& sb : req.outputBuffers) {
            if (!mStreams.count(sb.streamId)) {
                ALOGE("frame %d: unknown stream %d", r.frame, sb.streamId);
                return fromStatus(Status::ILLEGAL_ARGUMENT);
            }
            Buffer b = {sb.streamId, sb.bufferId, nullptr, -1};
            Status st = importBuffer(sb.streamId, sb.bufferId, sb.buffer, &b.handle);
            if (st != Status::OK) return fromStatus(st);
            if (!sb.acquireFence.fds.empty()) b.acquireFence = dup(sb.acquireFence.fds[0].get());
            r.buffers.push_back(b);
        }
        mQueue.push_back(std::move(r));
        (*count)++;
    }
    l.unlock();
    mRequestCv.notify_all();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::signalStreamFlush(const std::vector<int32_t>&, int32_t) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::switchToOffline(const std::vector<int32_t>&,
                                            CameraOfflineSessionInfo*,
                                            std::shared_ptr<ICameraOfflineSession>*) {
    return fromStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus Session::repeatingRequestEnd(int32_t, const std::vector<int32_t>&) {
    return ndk::ScopedAStatus::ok();
}

/* ---- request thread: settings -> engine controls, one request per frame ---- */

void Session::controlsFor(const HalMetadata& s, bool still, czcam_controls* ctl) {
    *ctl = {};
    /* a still's frame gets the ISP's noise reduction and sharpening in every mode */
    if (still) ctl->mask |= CZCAM_CTL_HIGH_QUALITY;

    /* the look: sent when a request brings another value than the engine has */
    {
        int look[4];
        bool changed = false;
        for (int i = 0; i < 4; i++) {
            camera_metadata_ro_entry e = s.find(kTagIspStyle + i);
            look[i] = e.count ? e.data.i32[0] : (mSentLook[i] < 0 ? (i ? 1 : 0) : mSentLook[i]);
            if (look[i] != mSentLook[i]) changed = true;
        }
        if (changed) {
            ctl->mask |= CZCAM_CTL_LOOK;
            ctl->style = look[0];
            ctl->local_tone = look[1] != 0;
            ctl->denoise = look[2] != 0;
            ctl->sharpen = look[3] != 0;
            for (int i = 0; i < 4; i++) mSentLook[i] = look[i];
        }
    }
    const auto& info = mDevice->info();

    if (mDevice->hasFlash()) {
        /*
         * Flash for stills with the LED held on (no strobe timing here): from
         * the AE precapture trigger, so the exposure settles with it, through
         * the still capture and a few frames more (requests run ahead of the
         * sensor). Without a precapture it comes on with the still itself.
         */
        const uint8_t flashMode = getU8(s, ANDROID_FLASH_MODE, ANDROID_FLASH_MODE_OFF);
        const uint8_t aeMode = getU8(s, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
        const uint8_t trigger = getU8(s, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
                                      ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
        const bool still = getU8(s, ANDROID_CONTROL_CAPTURE_INTENT, 0) ==
                           ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        const bool aeFlash = aeMode == ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH ||
                             (aeMode == ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH &&
                              (mDark || mFlashHold > 0));
        if (trigger == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL) {
            /*
             * CameraX cancels right after it has queued the still, and with an
             * extension (night mode) the stills come later still: a grace
             * period instead of off at once.
             */
            if (mFlashHold > kFlashAfterCancel) mFlashHold = kFlashAfterCancel;
        } else if (trigger == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START && aeFlash) {
            if (mFlashHold == 0) ALOGI("flash: on for the precapture");
            mFlashHold = kFlashPrecaptureMax;
        }
        /* a still inside a flash sequence keeps it lit, whatever its own AE mode */
        if (still && (aeFlash || mFlashHold > 0 || flashMode == ANDROID_FLASH_MODE_SINGLE)) {
            if (mFlashHold == 0) ALOGI("flash: on with the still (no precapture)");
            if (mFlashHold < kFlashAfterStill) mFlashHold = kFlashAfterStill;
            if (mFlashHold > kFlashAfterCancel) mFlashHold = kFlashAfterCancel;
        } else if (flashMode == ANDROID_FLASH_MODE_SINGLE && mFlashHold == 0) {
            mFlashHold = kFlashAfterStill;
        }
        if (mFlashHold == 1) ALOGI("flash: off");
        int torch = flashMode == ANDROID_FLASH_MODE_TORCH ? kTorchDefaultLevel
                    : mFlashHold > 0                      ? kTorchMaxLevel
                                                          : 0;
        if (mFlashHold > 0) mFlashHold--;
        if (torch != mTorch && Torch::get().set(torch)) mTorch = torch;
    }

    if (info.has_exposure) {
        int64_t us;
        float gain;
        /* a bracket's frame (all 3A off) has its time as asked, like a still */
        manualExposure(s,
                       still || getU8(s, ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO) ==
                                        ANDROID_CONTROL_MODE_OFF,
                       &us, &gain);
        if (us != mSentExposureUs || gain != mSentGain) {
            ctl->mask |= CZCAM_CTL_EXPOSURE;
            ctl->exposure_us = us;
            ctl->gain = gain;
            mSentExposureUs = us;
            mSentGain = gain;
        }
        camera_metadata_ro_entry c = s.find(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION);
        const float ev = c.count ? std::clamp(c.data.i32[0], -kEvSteps, kEvSteps) / 3.0f : 0.0f;
        if (ev != mSentEv) {
            ctl->mask |= CZCAM_CTL_EV;
            ctl->ev = ev;
            mSentEv = ev;
        }
    }
    if (info.has_lock) {
        const int aeLock = getU8(s, ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_OFF) ==
                           ANDROID_CONTROL_AE_LOCK_ON;
        const int awbLock = getU8(s, ANDROID_CONTROL_AWB_LOCK, ANDROID_CONTROL_AWB_LOCK_OFF) ==
                            ANDROID_CONTROL_AWB_LOCK_ON;
        if (aeLock != mSentAeLock || awbLock != mSentAwbLock) {
            ctl->mask |= CZCAM_CTL_LOCK;
            ctl->ae_lock = aeLock;
            ctl->awb_lock = awbLock;
            mSentAeLock = aeLock;
            mSentAwbLock = awbLock;
        }
    }
    if (!info.has_af) return;

    const uint8_t afMode = getU8(s, ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
    const uint8_t trigger = getU8(s, ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);
    const bool continuous = afMode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE ||
                            afMode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
    if (continuous && trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) mAfLocked = false;

    int mode;
    if (afMode == ANDROID_CONTROL_AF_MODE_OFF || afMode == ANDROID_CONTROL_AF_MODE_EDOF)
        mode = CZCAM_AF_MANUAL;
    else if (continuous)
        /* a locked continuous AF holds the lens where it is */
        mode = mAfLocked ? CZCAM_AF_MANUAL : CZCAM_AF_CONTINUOUS;
    else
        mode = CZCAM_AF_AUTO;
    if (mode != mSentAfMode) {
        ctl->mask |= CZCAM_CTL_AF_MODE;
        ctl->af_mode = mode;
        mSentAfMode = mode;
    }

    if (!continuous && mode == CZCAM_AF_AUTO) {
        if (trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
            ctl->mask |= CZCAM_CTL_AF_TRIGGER;
            ctl->af_trigger = CZCAM_AF_START;
        } else if (trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
            ctl->mask |= CZCAM_CTL_AF_TRIGGER;
            ctl->af_trigger = CZCAM_AF_CANCEL;
        }
    }

    /* AF region (active array = the engine's full output field) */
    int win[4] = {0, 0, 0, 0};
    camera_metadata_ro_entry e = s.find(ANDROID_CONTROL_AF_REGIONS);
    if (e.count >= 5 && e.data.i32[4] > 0 && e.data.i32[2] > e.data.i32[0] &&
        e.data.i32[3] > e.data.i32[1]) {
        /* the part of the field the sensor mode shows */
        win[0] = std::clamp(e.data.i32[0] - mFieldX, 0, mFieldW - 1);
        win[1] = std::clamp(e.data.i32[1] - mFieldY, 0, mFieldH - 1);
        win[2] = std::clamp(e.data.i32[2] - mFieldX, win[0] + 1, mFieldW) - win[0];
        win[3] = std::clamp(e.data.i32[3] - mFieldY, win[1] + 1, mFieldH) - win[1];
    }
    if (memcmp(win, mSentWindow, sizeof(win))) {
        ctl->mask |= CZCAM_CTL_AF_WINDOW;
        memcpy(ctl->af_window, win, sizeof(win));
        memcpy(mSentWindow, win, sizeof(win));
    }

    if (afMode == ANDROID_CONTROL_AF_MODE_OFF) {
        /* without a distance the lens stays where the autofocus left it (focus lock) */
        camera_metadata_ro_entry fd = s.find(ANDROID_LENS_FOCUS_DISTANCE);
        float d = fd.count ? std::clamp(fd.data.f[0], 0.0f, info.lens_max_dioptres) : mSentLens;
        if (fd.count && d != mSentLens) {
            ctl->mask |= CZCAM_CTL_LENS_POSITION;
            ctl->lens_dioptres = d;
            mSentLens = d;
        }
    } else {
        mSentLens = -1.0f;
    }
}

/*
 * AE off (or all 3A off): exposure time and sensitivity (ISO 100 = gain 1)
 * from the request. CONTROL_MODE_OFF is how our camera extension asks
 * (HDR bracket): the extension framework copies the app's AE mode over the
 * extension's own for the keys the extension declares.
 */
static bool aeOff(const HalMetadata& s) {
    return getU8(s, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON) ==
                   ANDROID_CONTROL_AE_MODE_OFF ||
           getU8(s, ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO) == ANDROID_CONTROL_MODE_OFF;
}

bool Session::manualExposure(const HalMetadata& s, bool still, int64_t* us, float* gain) const {
    const float kMinGain = kMinSensitivity / 100.0f, kMaxGain = mDevice->model().maxIso / 100.0f;
    *us = 0;
    *gain = 0;
    if (!mDevice->info().has_exposure || !aeOff(s)) return false;
    camera_metadata_ro_entry e = s.find(ANDROID_SENSOR_EXPOSURE_TIME);
    const int64_t ns = std::clamp<int64_t>(e.count ? e.data.i64[0] : mFrameNs / 2,
                                           kMinExposureNs, mDevice->maxExposureNs());
    const bool autoTime = e.count && e.data.i64[0] <= 0;
    const bool noTime = !e.count;
    e = s.find(ANDROID_SENSOR_SENSITIVITY);
    /* AE off and neither value (a session that does not pass them on): automatic */
    if (noTime && !e.count) return false;
    /*
     * A frame of a bracket (all 3A off) over the app's own manual values:
     * the step is in the exposure compensation, and moves what the app
     * left to us (the time; the gain with a set time).
     */
    float step = 0.0f;
    if (getU8(s, ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO) == ANDROID_CONTROL_MODE_OFF) {
        camera_metadata_ro_entry c = s.find(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION);
        if (c.count) step = std::clamp(c.data.i32[0], -kEvSteps, kEvSteps) / 3.0f;
    }
    *us = ns / 1000;
    if (autoTime) {
        /* ISO priority (the camera app's ISO button): the time for that brightness */
        const int32_t iso = std::clamp(e.count ? e.data.i32[0] : kMinSensitivity, kMinSensitivity,
                                       mDevice->model().maxIso);
        const float product = mAutoProduct.load();
        *gain = iso / 100.0f;
        /* the still takes the time the light asks for; the viewfinder shows
         * that brightness with gain (below) */
        *us = std::clamp<int64_t>(
                product > 0 ? int64_t(product / *gain * std::exp2(step)) : mFrameNs / 2000,
                kMinExposureNs / 1000,
                std::max<int64_t>(mFrameNs, mDevice->maxExposureNs()) / 1000);
    } else if (e.count && e.data.i32[0] <= 0) {
        /*
         * Shutter priority (the camera app's shutter speed slider): no
         * sensitivity given, so the gain that keeps the brightness the
         * automatic exposure last settled on (its time x gain), moved by
         * the exposure compensation (what makes a dark room brighter than
         * the automatic exposure could: that one ends at 1/30 s).
         */
        const float product = mAutoProduct.load();
        camera_metadata_ro_entry c = s.find(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION);
        const float ev = c.count ? std::clamp(c.data.i32[0], -kEvSteps, kEvSteps) / 3.0f : 0.0f;
        *gain = std::clamp((product > 0 ? product / float(*us) : 4.0f) * std::exp2(ev), kMinGain,
                           kMaxGain);
    } else {
        const int32_t iso = std::clamp(e.count ? e.data.i32[0] : kMinSensitivity, kMinSensitivity,
                                       mDevice->model().maxIso);
        /* both set: a bracket's step in the gain, what it cannot take in the time */
        const float want = iso / 100.0f * std::exp2(step);
        *gain = std::clamp(want, kMinGain, kMaxGain);
        if (step != 0.0f && want != *gain)
            *us = std::clamp<int64_t>(int64_t(*us * want / *gain), kMinExposureNs / 1000,
                                      std::max<int64_t>(mFrameNs, mDevice->maxExposureNs()) / 1000);
    }
    /*
     * Longer than a frame: for the still only. The viewfinder keeps its
     * frame rate and shows the brightness with gain, as far as that goes.
     */
    const int64_t frameUs = mFrameNs / 1000;
    if (!still && *us > frameUs) {
        *gain = std::clamp(*gain * float(*us) / float(frameUs), kMinGain, kMaxGain);
        *us = frameUs;
    }
    return true;
}

void Session::requestLoop() {
    std::unique_lock<std::mutex> l(mLock);
    while (true) {
        mRequestCv.wait(l, [this] {
            return mStopping || (!mFlushing && !mBarrier && !mQueue.empty() &&
                                 mEngineSlots > 0 && mConfigured);
        });
        if (mStopping) break;
        if (!mStreaming) {
            int ret = czcam_start(mCam);
            if (ret) {
                ALOGE("engine start: %d", ret);
                Request r = std::move(mQueue.front());
                mQueue.pop_front();
                l.unlock();
                failRequest(r);
                l.lock();
                continue;
            }
            placeThreads(mFast != 0);
            mStreaming = true;
            mStarted = true;
            mSentAfMode = -1;
            memset(mSentWindow, 0xff, sizeof(mSentWindow));
            mSentLens = -1.0f;
            mSentExposureUs = -1;
            mSentGain = -1.0f;
            mSentEv = -100.0f;
            mSentAeLock = mSentAwbLock = -1;
            for (int& v : mSentLook) v = -1;
            mAfLocked = false;
        }
        Request r = std::move(mQueue.front());
        mQueue.pop_front();
        czcam_controls ctl;
        bool still = false;
        for (const Buffer& b : r.buffers) {
            auto sit = mStreams.find(b.streamId);
            still |= sit != mStreams.end() && (sit->second.format == PixelFormat::BLOB ||
                                               sit->second.format == PixelFormat::RAW16);
        }
        controlsFor(r.settings, still, &ctl);
        if (mDevice->hasBurst()) {
            camera_metadata_ro_entry e = std::as_const(r.settings).find(kTagBurstMode);
            /* the replay waits for the recorder: a request with a buffer of its stream */
            bool recorder = false;
            for (const Buffer& b : r.buffers) {
                auto sit = mStreams.find(b.streamId);
                recorder |= sit != mStreams.end() &&
                            (static_cast<int64_t>(sit->second.stream.usage) &
                             static_cast<int64_t>(BufferUsage::VIDEO_ENCODER));
            }
            burstControl(l, e.count ? e.data.i32[0] : kBurstNone, recorder);
        }
        if ((ctl.mask & CZCAM_CTL_EXPOSURE) && ctl.exposure_us > 0) {
            r.manualUs = ctl.exposure_us;
            r.manualGain = ctl.gain;
            mBarrier = true;
        }
        const bool barrier = r.manualUs > 0;
        const uint64_t cookie = static_cast<uint32_t>(r.frame);
        mInflight.emplace(cookie, std::move(r));
        mEngineSlots--;
        l.unlock();
        int ret = czcam_queue(mCam, cookie, &ctl);
        l.lock();
        if (ret) {
            ALOGE("engine queue: %d", ret);
            mEngineSlots++;
            if (barrier) mBarrier = false;
            auto it = mInflight.find(cookie);
            if (it != mInflight.end()) {
                Request failed = std::move(it->second);
                mInflight.erase(it);
                l.unlock();
                failRequest(failed);
                l.lock();
            }
            mIdleCv.notify_all();
        }
    }
}

namespace {
constexpr char kBurstDir[] = "/data/vendor/cezanne-camera";
constexpr char kBurstFile[] = "/data/vendor/cezanne-camera/burst.bin";
constexpr int64_t kBurstRam = 2048ll << 20;
/* the storage's fast region is about 9 GB; this much stays free whatever there is */
constexpr int64_t kBurstFileMax = 12ll << 30, kBurstKeepFree = 3ll << 30;
}  // namespace

/* what a burst may put on the storage now */
int64_t Session::burstBudget() const {
    struct statvfs v;
    if (statvfs(kBurstDir, &v)) return 0;
    const int64_t free = int64_t(v.f_bavail) * v.f_frsize;
    return std::clamp<int64_t>(free - kBurstKeepFree, 0, kBurstFileMax);
}

/*
 * The request's burst mode against the engine's state; called locked, the
 * lock dropped around the engine calls (the stop waits for the store).
 */
void Session::burstControl(std::unique_lock<std::mutex>& l, int mode, bool recorder) {
    czcam_burst_status st;
    czcam_burst_get(mCam, &st);
    /* a burst begins where the requests begin to ask for one: one that ended by
     * itself (full) is not followed by another while they still ask */
    const bool begins = mode == kBurstCapture && mBurstAsked != kBurstCapture;
    mBurstAsked = mode;
    if (mode == kBurstNone &&
        (st.state == CZCAM_BURST_IDLE || st.state == CZCAM_BURST_PARKED ||
         st.state == CZCAM_BURST_STORED))
        return;
    l.unlock();
    if (begins && st.state != CZCAM_BURST_CAPTURE && st.state != CZCAM_BURST_REPLAY) {
        /* a new burst; one stored or parked before it is gone with this */
        const int64_t budget = burstBudget();
        /* the viewfinder keeps about 30 frames a second */
        const int every = std::max<int>(1, int(std::lround(double(kFrameDurationNs) / mFrameNs)));
        int ret = budget > 0 ? czcam_burst_start(mCam, kBurstFile, kBurstRam, budget, every)
                             : -ENOSPC;
        ALOGI("burst: capture, up to %.1f GB, viewfinder every %d: %d", budget / 1073741824.0,
              every, ret);
    } else if (st.state == CZCAM_BURST_CAPTURE && (mode != kBurstCapture || st.full)) {
        int ret = czcam_burst_stop(mCam);
        czcam_burst_get(mCam, &st);
        ALOGI("burst: %lld frames stored (%lld dropped%s), %.2f GB, %.1f a second: %d",
              (long long)st.stored, (long long)st.dropped, st.full ? ", full" : "",
              st.file_bytes / 1073741824.0,
              st.stored > 1 ? (st.stored - 1) * 1e9 / double(st.last_ns - st.first_ns) : 0.0, ret);
    } else if (mode == kBurstNone && st.state == CZCAM_BURST_REPLAY) {
        /*
         * The application stopped asking in the middle of a replay (its
         * recording ended, it went away): the burst stays for another try.
         */
        czcam_burst_park(mCam);
        ALOGI("burst: replay stopped after %lld of %lld frames, kept", (long long)st.replayed,
              (long long)st.stored);
    }
    czcam_burst_get(mCam, &st);
    if (mode == kBurstReplay && recorder &&
        (st.state == CZCAM_BURST_STORED || st.state == CZCAM_BURST_PARKED)) {
        int ret = czcam_burst_replay(mCam);
        ALOGI("burst: replay of %lld frames%s: %d", (long long)st.stored,
              st.state == CZCAM_BURST_PARKED ? " (kept from an earlier stream)" : "", ret);
    }
    l.lock();
}

/* ---- result thread: ISP frame -> output buffers, results ---- */

void Session::failRequest(Request& r) {
    for (auto& b : r.buffers)
        if (b.acquireFence >= 0) {
            ::close(b.acquireFence);
            b.acquireFence = -1;
        }
    std::vector<NotifyMsg> msgs(1);
    msgs[0].set<NotifyMsg::Tag::error>(ErrorMsg{r.frame, -1, ErrorCode::ERROR_REQUEST});
    send({std::move(msgs), {}});
    std::vector<CaptureResult> results(1);
    CaptureResult& res = results[0];
    res.frameNumber = r.frame;
    res.fmqResultSize = 0;
    res.partialResult = 0;
    res.inputBuffer.streamId = -1;
    for (auto& b : r.buffers) {
        StreamBuffer sb;
        sb.streamId = b.streamId;
        sb.bufferId = b.bufferId;
        sb.status = BufferStatus::ERROR;
        res.outputBuffers.push_back(std::move(sb));
    }
    send({{}, std::move(results)});
}

Session::Scratch* Session::scratch(int width, int height) {
    auto key = std::make_pair(width, height);
    auto it = mScratch.find(key);
    if (it != mScratch.end()) return &it->second;
    Scratch s;
    s.width = width;
    s.height = height;
    s.stride = align(width * 4, 64);
    s.size = size_t(s.stride) * height;
    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap < 0) {
        ALOGE("dma heap: %s", strerror(errno));
        return nullptr;
    }
    struct dma_heap_allocation_data alloc = {};
    alloc.len = s.size;
    alloc.fd_flags = O_RDWR | O_CLOEXEC;
    int ret = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc);
    ::close(heap);
    if (ret) {
        ALOGE("dma heap alloc %zu: %s", s.size, strerror(errno));
        return nullptr;
    }
    s.fd = alloc.fd;
    void* map = mmap(nullptr, s.size, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
    if (map == MAP_FAILED) {
        ::close(s.fd);
        return nullptr;
    }
    s.map = static_cast<uint8_t*>(map);
    return &(mScratch[key] = s);
}

void Session::freeScratch() {
    for (auto& [key, s] : mScratch) {
        mGpu.forget(reinterpret_cast<uintptr_t>(&s));
        munmap(s.map, s.size);
        ::close(s.fd);
    }
    mScratch.clear();
}

/*
 * A RAW16 buffer from the engine's raw frame that came with the request: 16
 * bits a pixel, the sensor's 10 in the low bits, as CAMSV wrote them.
 */
bool Session::fillRaw(int index, buffer_handle_t handle, int w, int h) {
    /* the sensor's 64 MP mode: the frame binned 2x2 per colour to the RAW16 size */
    const bool bin = mRaw.width == 2 * w && mRaw.height == 2 * h;
    if (index < 0 || index >= mRaw.buffer_count || (!bin && (mRaw.width != w || mRaw.height != h)))
        return false;
    if (mRawMaps.size() < size_t(mRaw.buffer_count)) mRawMaps.resize(mRaw.buffer_count);
    const czcam_buffer& rb = mRaw.buffers[index];
    auto& map = mRawMaps[index];
    if (!map.first) {
        void* p = mmap(nullptr, rb.offset + rb.size, PROT_READ, MAP_SHARED, rb.fd, 0);
        if (p == MAP_FAILED) {
            ALOGE("raw buffer %d: %s", index, strerror(errno));
            return false;
        }
        map = {p, rb.offset + rb.size};
    }
    uint8_t* dst = static_cast<uint8_t*>(mImporter.lock(
            handle, static_cast<uint64_t>(BufferUsage::CPU_WRITE_OFTEN), ::android::Rect(w, h)));
    uint32_t stride = 0;
    bool ok = false;
    if (dst && mImporter.getMonoPlanarStrideBytes(handle, &stride) == 0 &&
        stride >= uint32_t(w) * 2 && rb.stride >= uint32_t(bin ? 2 * w : w) * 2) {
        syncDmabuf(rb.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        const uint8_t* src = static_cast<const uint8_t*>(map.first) + rb.offset;
        for (int row = 0; row < h && bin; row++) {
            /* output (x, y) of colour (x & 1, y & 1): the four samples of that colour
             * in the 4x4 block, at (2x' + cx + {0, 2}, 2y' + cy + {0, 2}) */
            const int by = (row & ~1) * 2 + (row & 1);
            const uint16_t* r0 = reinterpret_cast<const uint16_t*>(src + size_t(by) * rb.stride);
            const uint16_t* r1 =
                    reinterpret_cast<const uint16_t*>(src + size_t(by + 2) * rb.stride);
            uint16_t* o = reinterpret_cast<uint16_t*>(dst + size_t(row) * stride);
            for (int x = 0; x < w; x++) {
                const int bx = (x & ~1) * 2 + (x & 1);
                o[x] = uint16_t((r0[bx] + r0[bx + 2] + r1[bx] + r1[bx + 2] + 2) >> 2);
            }
        }
        for (int row = 0; row < h && !bin; row++)
            memcpy(dst + size_t(row) * stride, src + size_t(row) * rb.stride, size_t(w) * 2);
        syncDmabuf(rb.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        ok = true;
    }
    if (dst) {
        int fence = mImporter.unlock(handle);
        if (fence >= 0) ::close(fence);
    }
    return ok;
}

/* the stream's centred share of the crop region, in ISP pixels */
void Session::cropFor(const HalMetadata& s, int width, int height, float crop[4]) const {
    const auto& info = mDevice->info();
    /* the part of the active array the sensor mode shows: the region's share of it */
    const float left = mFieldX, right = mFieldX + (mFieldW > 0 ? mFieldW : info.max_size[0]);
    const float top = mFieldY, bottom = mFieldY + (mFieldH > 0 ? mFieldH : info.max_size[1]);
    float x = left, y = top, w = right - left, h = bottom - top;
    camera_metadata_ro_entry e = s.find(ANDROID_SCALER_CROP_REGION);
    if (e.count >= 4 && e.data.i32[2] > 0 && e.data.i32[3] > 0) {
        x = std::clamp<float>(e.data.i32[0], left, right - 2);
        y = std::clamp<float>(e.data.i32[1], top, bottom - 2);
        w = std::clamp<float>(e.data.i32[0] + e.data.i32[2] - x, 2, right - x);
        h = std::clamp<float>(e.data.i32[1] + e.data.i32[3] - y, 2, bottom - y);
    }
    const float aspect = float(width) / height;
    if (w / h > aspect) {
        float nw = h * aspect;
        x += (w - nw) / 2;
        w = nw;
    } else {
        float nh = w / aspect;
        y += (h - nh) / 2;
        h = nh;
    }
    const float sx = float(mIsp.width) / (right - left);
    const float sy = float(mIsp.height) / (bottom - top);
    crop[0] = (x - left) * sx;
    crop[1] = (y - top) * sy;
    crop[2] = w * sx;
    crop[3] = h * sy;
}

void Session::update3A(const HalMetadata& s, const czcam_result& res, HalMetadata* out) {
    /* what the automatic exposure uses, for a later shutter-priority request */
    if (!aeOff(s) && res.exposure_us > 0 && res.analogue_gain > 0)
        mAutoProduct = float(res.exposure_us) * res.analogue_gain;
    const auto& info = mDevice->info();
    mFramesSinceStart++;

    /* AE / AWB: automatic only; settle, precapture runs a few frames */
    if (getU8(s, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, 0) ==
        ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START)
        /* with the flash on the exposure has to come down first */
    {
        mPrecaptureFrames = mFlashHold > 0 ? kFlashSettleMax : 3;
        mFlashSteady = 0;
        mFlashProduct = 0;
    } else if (getU8(s, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, 0) ==
             ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL)
        mPrecaptureFrames = 0;
    uint8_t ae;
    if (mDevice->info().has_exposure && aeOff(s)) {
        ae = ANDROID_CONTROL_AE_STATE_INACTIVE;
        mPrecaptureFrames = 0;
    } else if (mPrecaptureFrames > 0) {
        ae = ANDROID_CONTROL_AE_STATE_PRECAPTURE;
        mPrecaptureFrames--;
        if (mPrecaptureFrames > 3 && res.exposure_us > 0 && res.analogue_gain > 0) {
            /*
             * With the flash: the automatic exposure comes down from the
             * dark's values in steps, at the sensor mode's frame rate (a
             * fixed 15 frames left the still too bright, in the 64 MP and
             * 2x modes far too bright). Over once it stands still.
             */
            const float product = float(res.exposure_us) * res.analogue_gain;
            mFlashSteady = std::abs(product - mFlashProduct) <= 0.03f * product ? mFlashSteady + 1
                                                                                : 0;
            mFlashProduct = product;
            /* and the lens: in the dark it only finds its place in the LEDs' light */
            if (mFlashSteady >= kFlashSettleFrames && res.af_state != CZCAM_AF_SCANNING) {
                ALOGI("flash: exposure steady after %d frames (%lld us, gain %.2f)",
                      kFlashSettleMax - mPrecaptureFrames, (long long)res.exposure_us,
                      res.analogue_gain);
                mPrecaptureFrames = 0;
            }
        }
    } else if (info.has_lock && getU8(s, ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_OFF) ==
                                        ANDROID_CONTROL_AE_LOCK_ON) {
        ae = ANDROID_CONTROL_AE_STATE_LOCKED;
    } else {
        ae = mFramesSinceStart < kSettleFrames ? ANDROID_CONTROL_AE_STATE_SEARCHING
                                               : ANDROID_CONTROL_AE_STATE_CONVERGED;
        /* dark without the light: auto flash fires, and the client is told */
        if (!mTorch && res.exposure_us > 0 && res.analogue_gain > 0)
            mDark = res.exposure_us >= kDarkExposureUs && res.analogue_gain >= kDarkGain;
        if (ae == ANDROID_CONTROL_AE_STATE_CONVERGED && mDark && !mTorch && mDevice->hasFlash())
            ae = ANDROID_CONTROL_AE_STATE_FLASH_REQUIRED;
    }
    uint8_t awb = mFramesSinceStart < kSettleFrames ? ANDROID_CONTROL_AWB_STATE_SEARCHING
                                                    : ANDROID_CONTROL_AWB_STATE_CONVERGED;
    if (info.has_lock && getU8(s, ANDROID_CONTROL_AWB_LOCK, ANDROID_CONTROL_AWB_LOCK_OFF) ==
                                 ANDROID_CONTROL_AWB_LOCK_ON)
        awb = ANDROID_CONTROL_AWB_STATE_LOCKED;
    out->update(ANDROID_CONTROL_AE_STATE, &ae, 1);
    out->update(ANDROID_CONTROL_AWB_STATE, &awb, 1);

    /* AF: Android's state machine over the soft IPA's scan states */
    const uint8_t afMode = getU8(s, ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
    const uint8_t trigger = getU8(s, ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);
    /* a frame without the IPA's word (no lens position either): as the one before */
    const int e = res.lens_dioptres < 0 && info.has_af ? mAfEngineSeen : res.af_state;
    mAfEngineSeen = e;
    if (afMode != mAfModeSeen) {
        mAf = Af::Inactive;
        mAfPendingLock = false;
        mAfLocked = false;
        mAfModeSeen = afMode;
    }
    const bool continuous = afMode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE ||
                            afMode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
    auto lockNow = [&] {
        mAf = e == CZCAM_AF_FOCUSED ? Af::FocusedLocked : Af::NotFocusedLocked;
        mAfPendingLock = false;
        mAfLocked = true;
    };
    if (!info.has_af || afMode == ANDROID_CONTROL_AF_MODE_OFF ||
        afMode == ANDROID_CONTROL_AF_MODE_EDOF) {
        mAf = Af::Inactive;
    } else if (continuous) {
        if (trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
            mAf = Af::Inactive;
            mAfPendingLock = false;
            mAfLocked = false;
        } else if (trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
            if (e == CZCAM_AF_SCANNING && afMode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE)
                mAfPendingLock = true;
            else
                lockNow();
        } else if (mAfPendingLock && e != CZCAM_AF_SCANNING) {
            lockNow();
        }
        if (mAf != Af::FocusedLocked && mAf != Af::NotFocusedLocked) {
            switch (e) {
                case CZCAM_AF_SCANNING: mAf = Af::PassiveScan; break;
                case CZCAM_AF_FOCUSED: mAf = Af::PassiveFocused; break;
                case CZCAM_AF_FAILED: mAf = Af::PassiveUnfocused; break;
                default: mAf = Af::Inactive; break;
            }
        }
    } else {
        /* AUTO / MACRO */
        if (trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
            mAf = Af::Inactive;
        } else if (trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
            mAf = Af::ActiveScan;
            mAfScanSeen = false;
            mAfScanFrames = 0;
        } else if (mAf == Af::ActiveScan) {
            mAfScanFrames++;
            if (e == CZCAM_AF_SCANNING) mAfScanSeen = true;
            if ((mAfScanSeen || mAfScanFrames > 3) && e == CZCAM_AF_FOCUSED)
                mAf = Af::FocusedLocked;
            else if ((mAfScanSeen || mAfScanFrames > 3) && e == CZCAM_AF_FAILED)
                mAf = Af::NotFocusedLocked;
            else if (mAfScanFrames > 90)
                mAf = Af::NotFocusedLocked;
        }
    }
    if (mAf != mAfLogged || trigger != ANDROID_CONTROL_AF_TRIGGER_IDLE) {
        ALOGD("AF mode %u trigger %u engine %d lens %.2f: state %d -> %d", afMode, trigger, e,
              res.lens_dioptres, static_cast<int>(mAfLogged), static_cast<int>(mAf));
        mAfLogged = mAf;
    }
    uint8_t af;
    switch (mAf) {
        case Af::PassiveScan: af = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN; break;
        case Af::PassiveFocused: af = ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED; break;
        case Af::PassiveUnfocused: af = ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED; break;
        case Af::ActiveScan: af = ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN; break;
        case Af::FocusedLocked: af = ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED; break;
        case Af::NotFocusedLocked: af = ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED; break;
        default: af = ANDROID_CONTROL_AF_STATE_INACTIVE; break;
    }
    out->update(ANDROID_CONTROL_AF_STATE, &af, 1);
    uint8_t lensState = e == CZCAM_AF_SCANNING ? ANDROID_LENS_STATE_MOVING
                                               : ANDROID_LENS_STATE_STATIONARY;
    out->update(ANDROID_LENS_STATE, &lensState, 1);
    float dist = res.lens_dioptres >= 0 ? res.lens_dioptres : 0.0f;
    out->update(ANDROID_LENS_FOCUS_DISTANCE, &dist, 1);

    uint8_t flash = !mDevice->hasFlash() ? ANDROID_FLASH_STATE_UNAVAILABLE
                    : mTorch                ? ANDROID_FLASH_STATE_FIRED
                                            : ANDROID_FLASH_STATE_READY;
    out->update(ANDROID_FLASH_STATE, &flash, 1);
}

bool Session::writeJpeg(const Request& r, const Buffer& b, const StreamInfo& si,
                        const Scratch* src, const uint8_t* direct, uint32_t directStride,
                        const Scratch* thumb, const HalMetadata& result) {
    const int w = si.stream.width, h = si.stream.height;
    const int quality = getU8(r.settings, ANDROID_JPEG_QUALITY, 95);
    const int thumbQuality = getU8(r.settings, ANDROID_JPEG_THUMBNAIL_QUALITY, 85);

    std::vector<uint8_t> thumbJpeg;
    if (thumb) {
        thumbJpeg.resize(size_t(thumb->width) * thumb->height + 4096);
        ssize_t n = encodeJpeg(thumb->map, thumb->stride, thumb->width, thumb->height,
                               thumbQuality, nullptr, 0, thumbJpeg.data(), thumbJpeg.size());
        thumbJpeg.resize(n > 0 ? n : 0);
    }
    std::unique_ptr<ExifUtils> exif(ExifUtils::create());
    const uint8_t* app1 = nullptr;
    size_t app1Size = 0;
    if (exif && exif->initialize()) {
        exif->setFromMetadata(result, w, h);
        exif->setMake("Xiaomi");
        exif->setModel("Redmi K30 Ultra");
        if (exif->generateApp1(thumbJpeg.empty() ? nullptr : thumbJpeg.data(),
                               thumbJpeg.size())) {
            app1 = exif->getApp1Buffer();
            app1Size = exif->getApp1Length();
        }
    }

    size_t bufSize = si.stream.bufferSize > 0 ? size_t(si.stream.bufferSize)
                                              : size_t(mDevice->jpegMaxSize());
    buffer_handle_t handle = b.handle;
    uint8_t* out = static_cast<uint8_t*>(mImporter.lock(
            handle, static_cast<uint64_t>(BufferUsage::CPU_WRITE_OFTEN), bufSize));
    if (!out) {
        ALOGE("frame %d: cannot map the JPEG buffer", r.frame);
        return false;
    }
    const uint8_t* rgba = direct ? direct : src->map;
    const uint32_t stride = direct ? directStride : src->stride;
    ssize_t size = encodeJpeg(rgba, stride, w, h, quality, app1, app1Size, out,
                              bufSize - sizeof(CameraBlob));
    if (size > 0) {
        CameraBlob blob{CameraBlobId::JPEG, static_cast<int32_t>(size)};
        memcpy(out + bufSize - sizeof(CameraBlob), &blob, sizeof(blob));
    }
    int fence = mImporter.unlock(handle);
    if (fence >= 0) ::close(fence);
    return size > 0;
}

namespace {
int64_t nowNs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}
/* stage times of the frames, logged every 240 (setprop vendor.cezanne.camera.profile 1) */
struct Profile {
    int64_t gpu = 0, cpu = 0, send = 0, total = 0, gap = 0, first = 0;
    int n = 0;
    uint32_t lastSeq = 0;
    int skipped = 0, noSlot = 0;
    int64_t inflight = 0, queued = 0;
    int64_t firstTs = 0, exposure = 0;
    uint32_t firstSeq = 0;
} gProfile;
}  // namespace

void Session::completeRequest(Request& r, const Done& d) {
    const int64_t pT0 = nowNs();
    /*
     * A frame out of a burst's store has the time it was taken: one of the
     * past, earlier than frames this stream has already delivered. Such
     * frames continue the stream's timestamps instead, at their own
     * spacing (a recording of them plays at the rate they were taken at).
     */
    /*
     * The time Android gets is the start of the first row's exposure on
     * the clock the sensors' events have (CLOCK_BOOTTIME: timestamp source
     * REALTIME, what lets an application put gyroscope samples next to a
     * frame). The engine's is the kernel's at the end of the frame's
     * readout, CLOCK_MONOTONIC: back by the readout, the exposure and
     * kStampLatencyNs (see there).
     */
    {
        timespec b, m;
        clock_gettime(CLOCK_BOOTTIME, &b);
        clock_gettime(CLOCK_MONOTONIC, &m);
        const int64_t offset = (b.tv_sec - m.tv_sec) * 1000000000LL + (b.tv_nsec - m.tv_nsec);
        /* the same until the phone has slept: not every frame's own reading of two clocks */
        if (std::llabs(offset - mBootOffsetNs) > 1000000) mBootOffsetNs = offset;
    }
    const int64_t exposedNs = d.result.exposure_us > 0 ? d.result.exposure_us * 1000 : mFrameNs / 2;
    int64_t ts = d.result.timestamp_ns + mBootOffsetNs - readoutNs() - exposedNs - kStampLatencyNs;
    const bool replayed = d.result.replayed;
    if (replayed) {
        if (!mReplayBaseNs) {
            /* after the last frame delivered; a stream that begins with a replay: now */
            mReplayBaseNs = mLastResultNs ? mLastResultNs + mFrameNs : pT0 + mBootOffsetNs;
            mReplayFirstNs = ts;
        }
        ts = mReplayBaseNs + (ts - mReplayFirstNs);
    } else {
        mReplayBaseNs = 0;
        /* a replay faster than the frames were taken ends ahead of the clock */
        if (ts <= mLastResultNs) ts = mLastResultNs + 1000000;
    }
    mLastResultNs = ts;
    int burstMode = kBurstNone;
    if (mDevice->hasBurst()) {
        camera_metadata_ro_entry e = std::as_const(r.settings).find(kTagBurstMode);
        if (e.count) burstMode = e.data.i32[0];
    }

    /* shutter first */
    std::vector<NotifyMsg> msgs(1);
    msgs[0].set<NotifyMsg::Tag::shutter>(ShutterMsg{r.frame, ts, ts});
    send({std::move(msgs), {}});

    HalMetadata result = r.settings;
    update3A(r.settings, d.result, &result);
    result.update(ANDROID_SENSOR_TIMESTAMP, &ts, 1);
    if (getU8(std::as_const(r.settings), ANDROID_STATISTICS_FACE_DETECT_MODE,
              ANDROID_STATISTICS_FACE_DETECT_MODE_OFF) != ANDROID_STATISTICS_FACE_DETECT_MODE_OFF) {
        /* the detector's latest: a few frames old, it looks at five frames a second */
        if (!replayed && mFaces.due()) feedFaces(d.buffer);
        const std::vector<Faces::Face> faces = mFaces.latest();
        std::vector<int32_t> rects;
        std::vector<uint8_t> scores;
        for (const Faces::Face& f : faces) {
            rects.insert(rects.end(), f.rect, f.rect + 4);
            scores.push_back(f.score);
        }
        result.update(ANDROID_STATISTICS_FACE_RECTANGLES, rects.data(), rects.size());
        result.update(ANDROID_STATISTICS_FACE_SCORES, scores.data(), scores.size());
    }
    if (mDevice->hasBurst()) {
        czcam_burst_status st;
        czcam_burst_get(mCam, &st);
        const int32_t state = st.state;
        const int32_t frames[3] = {int32_t(st.stored), int32_t(st.replayed), int32_t(st.dropped)};
        if (pT0 - mBurstCheckedNs > 500000000 || state == CZCAM_BURST_CAPTURE) {
            /*
             * How long a burst can be: the storage's budget over what a
             * second of frames takes. Measured while one is captured;
             * before that a third of the raw frame (dark scenes take less,
             * bright ones more).
             */
            const auto& in = mDevice->info();
            const int* raw = mFast == 3 ? in.fast3_raw_size : mFast == 2 ? in.fast2_raw_size
                           : mFast == 1 ? in.fast_raw_size : in.raw_size;
            double frameBytes = double(raw[0]) * raw[1] * 2 / 3;
            int64_t budget = burstBudget();
            if (state == CZCAM_BURST_CAPTURE && st.stored > 30 && st.file_bytes > 0) {
                frameBytes = double(st.file_bytes + st.ram_bytes) / st.stored;
                budget -= st.file_bytes;
            }
            mBurstCapacityMs = int32_t(std::clamp(budget / frameBytes * (mFrameNs / 1e6), 0.0, 3.6e6));
            mBurstCheckedNs = pT0;
        }
        result.update(kTagBurstState, &state, 1);
        result.update(kTagBurstFrames, frames, 3);
        result.update(kTagBurstCapacityMs, &mBurstCapacityMs, 1);
    }
    /* video stabilisation: the frame's streams (not stills) get a moved crop window */
    const bool eis = getU8(r.settings, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
                           ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF) ==
                     ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON;
    if (eis && !mEis.running()) mEis.start();
    if (!eis && mEis.running()) mEis.stop();
    const auto& eisInfo = mDevice->info();
    const float eisCell = eisInfo.unit_cell_nm[0] ? eisInfo.unit_cell_nm[0] / 1e6f
                                                  : mDevice->model().pixelUm / 1000;
    const float eisFocalPx = eisCell > 0 ? mDevice->model().focalLength /
                                                   ((mFieldW > 0 ? mFieldW : eisInfo.max_size[0]) * eisCell) * mIsp.width
                                           : mIsp.width;
    const int eisOrientation = (360 - eisInfo.rotation) % 360;
    int64_t exposure = d.result.exposure_us > 0 ? d.result.exposure_us * 1000 : mFrameNs;
    result.update(ANDROID_SENSOR_EXPOSURE_TIME, &exposure, 1);
    int32_t iso = d.result.analogue_gain > 0 ? int32_t(std::lround(d.result.analogue_gain * 100))
                                             : 100;
    result.update(ANDROID_SENSOR_SENSITIVITY, &iso, 1);
    if (mDevice->rawCalibrated()) {
        /*
         * For a DNG: the white point in the sensor's colours from the white
         * balance gains the ISP used (red and blue against green), a noise
         * model (S from MIUI's DNG, ISO 100: 1.8e-4, growing with the gain;
         * O the sensor's read noise as measured, ModelInfo::noise: the
         * 5e-7 g^2 that stood here was 38 times the main sensor's at ISO
         * 3200, and Google Camera's merge took dark pictures for noise),
         * no green split.
         */
        const float gr = d.result.colour_gains[0] > 0 ? d.result.colour_gains[0] : mLastGains[0];
        const float gb = d.result.colour_gains[1] > 0 ? d.result.colour_gains[1] : mLastGains[1];
        mLastGains[0] = gr;
        mLastGains[1] = gb;
        const camera_metadata_rational_t neutral[3] = {
                {int32_t(std::lround(10000.0f / std::max(gr, 0.1f))), 10000},
                {10000, 10000},
                {int32_t(std::lround(10000.0f / std::max(gb, 0.1f))), 10000}};
        result.update(ANDROID_SENSOR_NEUTRAL_COLOR_POINT, neutral, 3);
        const double gain = iso / 100.0;
        const double* rn = mDevice->model().noise;
        const double o = rn[0] + rn[1] * gain + rn[2] * gain * gain;
        const double noise[8] = {1.8e-4 * gain, o, 1.8e-4 * gain, o,
                                 1.8e-4 * gain, o, 1.8e-4 * gain, o};
        result.update(ANDROID_SENSOR_NOISE_PROFILE, noise, 8);
        const float split = 0.0f;
        result.update(ANDROID_SENSOR_GREEN_SPLIT, &split, 1);
        /*
         * What Google Camera's HDR+ reads next to the RAW frames: the white
         * balance as gains (R, G, G, B), the matrix from the balanced sensor
         * colours to linear sRGB (the calibration's forward matrices, D65
         * and Standard A mixed by the colour temperature in 1/T, then XYZ
         * D50 to sRGB), and, asked for, the lens shading map.
         */
        const float gains[4] = {gr, 1.0f, 1.0f, gb};
        result.update(ANDROID_COLOR_CORRECTION_GAINS, gains, 4);
        const Calibration& cal = *mDevice->model().calibration;
        static const float kXyzToSrgb[9] = {3.1338561f, -1.6168667f, -0.4906146f,
                                            -0.9787684f, 1.9161415f, 0.0334540f,
                                            0.0719453f, -0.2289914f, 1.4052427f};
        const float kelvin = d.result.colour_temperature > 0 ? d.result.colour_temperature : 5000;
        const float mix = std::clamp((1.0f / kelvin - 1.0f / 6504) / (1.0f / 2856 - 1.0f / 6504),
                                     0.0f, 1.0f);
        camera_metadata_rational_t transform[9];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                float v = 0;
                for (int k = 0; k < 3; k++)
                    v += kXyzToSrgb[i * 3 + k] * (cal.forward1[k * 3 + j] * (1 - mix) +
                                                  cal.forward2[k * 3 + j] * mix) / 100000;
                transform[i * 3 + j] = {int32_t(std::lround(v * 10000)), 10000};
            }
        result.update(ANDROID_COLOR_CORRECTION_TRANSFORM, transform, 9);
        auto shading = std::as_const(result).find(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE);
        if (shading.count && shading.data.u8[0] == ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON) {
            const std::vector<float>& map = mDevice->shadingMap();
            result.update(ANDROID_STATISTICS_LENS_SHADING_MAP, map.data(), map.size());
        }
        /* DngCreator's BaselineExposure wants it: no gain after the raw frame */
        const int32_t boost = 100;
        result.update(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST, &boost, 1);
    }
    int64_t duration = std::max(mFrameNs, exposure);
    result.update(ANDROID_SENSOR_FRAME_DURATION, &duration, 1);
    int64_t skew = readoutNs();
    result.update(ANDROID_SENSOR_ROLLING_SHUTTER_SKEW, &skew, 1);
    uint8_t depth = kMaxInflight;
    result.update(ANDROID_REQUEST_PIPELINE_DEPTH, &depth, 1);
    uint8_t flicker = ANDROID_STATISTICS_SCENE_FLICKER_NONE;
    result.update(ANDROID_STATISTICS_SCENE_FLICKER, &flicker, 1);

    /* the ISP frame on the GPU */
    std::unique_lock<std::mutex> l(mLock);
    const czcam_stream isp = mIsp;
    const uint32_t generation = mIspGeneration;
    std::vector<uintptr_t> forget;
    forget.swap(mForget);
    std::map<int32_t, StreamInfo> streams = mStreams;
    l.unlock();
    if (generation != mGpuGeneration) {
        for (int i = 0; i < CZCAM_MAX_BUFFERS; i++) mGpu.forget(kIspKeyBase + i);
        freeScratch();
        mGpuGeneration = generation;
    }
    for (uintptr_t k : forget) {
        mGpu.forget(k);
        mGpu.forget(k + 1);     /* an NV12 buffer's second plane */
    }

    const czcam_buffer& ib = isp.buffers[d.buffer];
    GpuImage* src = mGpuOk ? mGpu.import(kIspKeyBase + d.buffer,
                                         {ib.fd, ib.offset, ib.stride, isp.width, isp.height,
                                          DRM_FORMAT_ABGR8888},
                                         false)
                           : nullptr;

    std::vector<BufferStatus> status(r.buffers.size(), BufferStatus::ERROR);
    /* CPU stages after the GPU pass: (buffer index, scratch) */
    struct Cpu {
        size_t index;
        Scratch* scratch;
        Scratch* thumb;
        bool direct;
    };
    std::vector<Cpu> cpu;
    /* does the request feed a video encoder (a recording in progress)? */
    bool recording = false;
    for (const Buffer& rb : r.buffers) {
        auto rs = streams.find(rb.streamId);
        if (rs != streams.end() && (static_cast<int64_t>(rs->second.stream.usage) &
                                     static_cast<int64_t>(BufferUsage::VIDEO_ENCODER)))
            recording = true;
    }
    for (size_t i = 0; i < r.buffers.size(); i++) {
        Buffer& b = r.buffers[i];
        if (b.acquireFence >= 0) {
            sync_wait(b.acquireFence, 1000);
            ::close(b.acquireFence);
            b.acquireFence = -1;
        }
        auto sit = streams.find(b.streamId);
        if (sit == streams.end()) continue;
        if (sit->second.format == PixelFormat::RAW16) {
            if (fillRaw(d.buffer, b.handle, sit->second.stream.width, sit->second.stream.height))
                status[i] = BufferStatus::OK;
            continue;
        }
        if (!src) continue;
        const StreamInfo& si = sit->second;
        /*
         * While the request says "replay", the recorder's stream takes
         * the burst's frames only: the sensor's own, before the first and
         * after the last of them, are dropped there (a buffer error), so
         * the recording is the burst and nothing else.
         */
        if (burstMode == kBurstReplay && !replayed &&
            (static_cast<int64_t>(si.stream.usage) &
             static_cast<int64_t>(BufferUsage::VIDEO_ENCODER)))
            continue;
        const int w = si.stream.width, h = si.stream.height;
        float crop[4];
        cropFor(r.settings, w, h, crop);
        if (eis && !replayed && si.format != PixelFormat::BLOB)
            mEis.apply(d.result.timestamp_ns, eisFocalPx, eisOrientation, isp.width, isp.height,
                       crop);

        if (si.format == PixelFormat::BLOB) {
            const bool full = crop[0] < 0.5f && crop[1] < 0.5f && w == isp.width &&
                              h == isp.height && std::fabs(crop[2] - isp.width) < 1.0f &&
                              std::fabs(crop[3] - isp.height) < 1.0f;
            Scratch* s = nullptr;
            if (!full) {
                s = scratch(w, h);
                if (!s || !mGpu.blit(src, crop,
                                     mGpu.import(reinterpret_cast<uintptr_t>(s),
                                                 {s->fd, 0, s->stride, w, h, DRM_FORMAT_ABGR8888},
                                                 true)))
                    continue;
            }
            Scratch* t = nullptr;
            camera_metadata_ro_entry ts = std::as_const(r.settings).find(ANDROID_JPEG_THUMBNAIL_SIZE);
            if (ts.count >= 2 && ts.data.i32[0] > 0 && ts.data.i32[1] > 0) {
                const int tw = ts.data.i32[0], th = ts.data.i32[1];
                float tcrop[4];
                cropFor(r.settings, tw, th, tcrop);
                t = scratch(tw, th);
                if (t && !mGpu.blit(src, tcrop,
                                    mGpu.import(reinterpret_cast<uintptr_t>(t),
                                                {t->fd, 0, t->stride, tw, th, DRM_FORMAT_ABGR8888},
                                                true)))
                    t = nullptr;
            }
            cpu.push_back({i, s, t, full});
            continue;
        }

        if (si.format == PixelFormat::RGBA_8888 || si.format == PixelFormat::RGBX_8888) {
            const cros_gralloc_handle* ch = crosHandle(b.handle);
            /*
             * Above 1080p at 60 frames a second the viewfinder takes every
             * other frame while the encoder gets them all (its buffer goes
             * back as an error: the frame before stays on the screen). The
             * GPU's passes for a frame came to 14 of its 16.7 ms and a few
             * frames in a hundred were lost; without this one, none.
             */
            static const bool halfViewfinder =
                    android::base::GetBoolProperty("vendor.cezanne.camera.viewfinder_half", true);
            if (halfViewfinder && mBurstOnly && recording && !replayed &&
                (d.result.sequence & 1))
                continue;
            if (ch && ch->strides[0] % 64 == 0) {
                GpuImage* dst = mGpu.import(
                        reinterpret_cast<uintptr_t>(b.handle),
                        {ch->fds[0], ch->offsets[0], ch->strides[0], w, h,
                         si.format == PixelFormat::RGBX_8888 ? uint32_t(DRM_FORMAT_XBGR8888)
                                                             : uint32_t(DRM_FORMAT_ABGR8888)},
                        true);
                if (dst && mGpu.blit(src, crop, dst)) status[i] = BufferStatus::OK;
                continue;
            }
        }
        if (si.format == PixelFormat::YCBCR_420_888 && mGpuNv12) {
            /*
             * NV12 (the video encoder's buffers) straight from the GPU, a
             * pass per plane; the CPU conversion below took 7-12 ms of a
             * 1080p frame.
             */
            const cros_gralloc_handle* ch = crosHandle(b.handle);
            if (ch && ch->format == DRM_FORMAT_NV12 && ch->num_planes == 2 && !(w & 1) &&
                !(h & 1) && ch->strides[0] % 64 == 0 && ch->strides[1] % 64 == 0) {
                const uintptr_t key = reinterpret_cast<uintptr_t>(b.handle);
                GpuImage* py = mGpu.import(
                        key, {ch->fds[0], ch->offsets[0], ch->strides[0], w, h, DRM_FORMAT_R8},
                        true);
                GpuImage* puv = mGpu.import(key + 1,
                                            {ch->fds[1], ch->offsets[1], ch->strides[1], w / 2,
                                             h / 2, DRM_FORMAT_GR88},
                                            true);
                if (py && puv && mGpu.blitNv12(src, crop, py, puv)) {
                    status[i] = BufferStatus::OK;
                    continue;
                }
                ALOGW("no NV12 planes on the GPU: converting on the CPU");
                mGpuNv12 = false;
            }
        }
        /* YUV, or RGBA the GPU cannot render into: via a scratch buffer */
        Scratch* s = scratch(w, h);
        if (s && mGpu.blit(src, crop,
                           mGpu.import(reinterpret_cast<uintptr_t>(s),
                                       {s->fd, 0, s->stride, w, h, DRM_FORMAT_ABGR8888}, true)))
            cpu.push_back({i, s, nullptr, false});
    }
    const int64_t pT1 = nowNs();
    /*
     * Nothing here reads the pixels (no JPEG, no CPU conversion) in a fast
     * session: the sender thread waits for the GPU instead (Outgoing).
     */
    int doneFence = -1;
    if (src && cpu.empty() && mFast) doneFence = mGpu.fence();
    if (src && doneFence < 0) mGpu.finish();
    const int64_t pT2 = nowNs();

    for (const Cpu& c : cpu) {
        Buffer& b = r.buffers[c.index];
        const StreamInfo& si = streams[b.streamId];
        const int w = si.stream.width, h = si.stream.height;
        if (c.scratch) syncDmabuf(c.scratch->fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        if (c.thumb) syncDmabuf(c.thumb->fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);

        if (si.format == PixelFormat::BLOB) {
            uint8_t* map = nullptr;
            size_t mapSize = 0;
            if (c.direct) {
                mapSize = size_t(ib.offset) + ib.size;
                void* p = mmap(nullptr, mapSize, PROT_READ, MAP_SHARED, ib.fd, 0);
                if (p != MAP_FAILED) {
                    map = static_cast<uint8_t*>(p);
                    syncDmabuf(ib.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
                }
            }
            if (!c.direct || map) {
                if (writeJpeg(r, b, si, c.scratch, map ? map + ib.offset : nullptr, ib.stride,
                              c.thumb, result))
                    status[c.index] = BufferStatus::OK;
            }
            if (map) {
                syncDmabuf(ib.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
                munmap(map, mapSize);
            }
        } else if (si.format == PixelFormat::YCBCR_420_888) {
            buffer_handle_t handle = b.handle;
            android_ycbcr y = mImporter.lockYCbCr(
                    handle, static_cast<uint64_t>(BufferUsage::CPU_WRITE_OFTEN),
                    ::android::Rect(w, h));
            if (y.y) {
                const uint8_t* rgba = c.scratch->map;
                uint8_t* cb = static_cast<uint8_t*>(y.cb);
                uint8_t* cr = static_cast<uint8_t*>(y.cr);
                int ret;
                if (y.chroma_step == 2 && cr == cb + 1)
                    ret = libyuv::ABGRToNV12(rgba, c.scratch->stride, static_cast<uint8_t*>(y.y),
                                             y.ystride, cb, y.cstride, w, h);
                else if (y.chroma_step == 2 && cb == cr + 1)
                    ret = libyuv::ABGRToNV21(rgba, c.scratch->stride, static_cast<uint8_t*>(y.y),
                                             y.ystride, cr, y.cstride, w, h);
                else
                    ret = libyuv::ABGRToI420(rgba, c.scratch->stride, static_cast<uint8_t*>(y.y),
                                             y.ystride, cb, y.cstride, cr, y.cstride, w, h);
                if (ret == 0) status[c.index] = BufferStatus::OK;
                int fence = mImporter.unlock(handle);
                if (fence >= 0) ::close(fence);
            }
        } else {
            /* RGBA with a stride the GPU cannot take */
            buffer_handle_t handle = b.handle;
            uint8_t* dst = static_cast<uint8_t*>(mImporter.lock(
                    handle, static_cast<uint64_t>(BufferUsage::CPU_WRITE_OFTEN),
                    ::android::Rect(w, h)));
            uint32_t stride = 0;
            if (dst && mImporter.getMonoPlanarStrideBytes(handle, &stride) == 0) {
                for (int row = 0; row < h; row++)
                    memcpy(dst + size_t(row) * stride, c.scratch->map + size_t(row) * c.scratch->stride,
                           size_t(w) * 4);
                status[c.index] = BufferStatus::OK;
            }
            if (dst) {
                int fence = mImporter.unlock(handle);
                if (fence >= 0) ::close(fence);
            }
        }
        if (c.scratch) syncDmabuf(c.scratch->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        if (c.thumb) syncDmabuf(c.thumb->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    }

    const int64_t pT3 = nowNs();
    /* the ISP buffer goes back to the engine: here, or by the sender after the GPU's fence */
    uint32_t engineEpoch = 0;
    if (doneFence < 0) {
        czcam_release(mCam, d.buffer);
        {
            std::lock_guard<std::mutex> g(mLock);
            mEngineSlots++;
        }
        mRequestCv.notify_all();
    } else {
        std::lock_guard<std::mutex> g(mLock);
        engineEpoch = mEngineEpoch;
    }

    std::vector<NotifyMsg> errors;
    std::vector<CaptureResult> results(1);
    CaptureResult& res = results[0];
    res.frameNumber = r.frame;
    res.fmqResultSize = 0;
    res.partialResult = 1;
    res.inputBuffer.streamId = -1;
    const camera_metadata_t* raw = result.getAndLock();
    toAidl(raw, &res.result);
    result.unlock(raw);
    for (size_t i = 0; i < r.buffers.size(); i++) {
        StreamBuffer sb;
        sb.streamId = r.buffers[i].streamId;
        sb.bufferId = r.buffers[i].bufferId;
        sb.status = status[i];
        res.outputBuffers.push_back(std::move(sb));
        if (status[i] != BufferStatus::OK) {
            NotifyMsg m;
            m.set<NotifyMsg::Tag::error>(
                    ErrorMsg{r.frame, r.buffers[i].streamId, ErrorCode::ERROR_BUFFER});
            errors.push_back(std::move(m));
        }
    }
    {
        Outgoing o{std::move(errors), std::move(results)};
        if (doneFence >= 0) {
            o.fence = doneFence;
            o.ispBuffer = d.buffer;
            o.engineEpoch = engineEpoch;
        }
        send(std::move(o));
    }
    {
        const int64_t pT4 = nowNs();
        Profile& p = gProfile;
        if (!p.n) {
            p.first = pT0;
            p.firstTs = d.result.timestamp_ns;
            p.firstSeq = d.result.sequence;
        }
        p.exposure += d.result.exposure_us;
        if (p.lastSeq && d.result.sequence > p.lastSeq + 1)
            p.skipped += d.result.sequence - p.lastSeq - 1;
        if (mEngineSlots <= 1) p.noSlot++;
        {
            std::lock_guard<std::mutex> g(mLock);
            p.inflight += mInflight.size();
            p.queued += mQueue.size();
        }
        const uint32_t seq = d.result.sequence;
        p.gpu += pT1 - pT0;
        p.gap += pT2 - pT1;
        p.cpu += pT3 - pT2;
        p.send += pT4 - pT3;
        p.total += pT4 - pT0;
        if (++p.n == 240) {
            char on[PROP_VALUE_MAX] = "";
            __system_property_get("vendor.cezanne.camera.profile", on);
            if (on[0] == '1')
                ALOGI("profile: %.1f fps; per frame ms: blits %.2f finish %.2f cpu %.2f send %.2f "
                  "total %.2f; %d sensor frames skipped, %d times engine slots <= 1, in engine %.1f, "
                  "waiting %.1f; sensor frame %.2f ms, exposure %.2f ms",
                  240e9 / (pT4 - p.first), p.gpu / 240e6, p.gap / 240e6, p.cpu / 240e6,
                  p.send / 240e6, p.total / 240e6, p.skipped, p.noSlot, p.inflight / 240.0,
                  p.queued / 240.0,
                  d.result.sequence > p.firstSeq
                          ? (d.result.timestamp_ns - p.firstTs) / 1e6 /
                                    (d.result.sequence - p.firstSeq)
                          : 0.0,
                  p.exposure / 240e3);
            p = Profile();
        }
        p.lastSeq = seq;
    }
}

/*
 * A frame for a request with a new manual exposure: the sensor takes the
 * values a few frames late. While the frame does not show them (and they
 * still change: values outside the sensor's range never match), its buffer
 * goes back and the request is queued again. Called locked; true if queued.
 */
/* the mean of a coarse sample of an ISP frame (ABGR8888), 0..255; called locked */
void Session::feedFaces(int buffer) {
    if (buffer < 0 || buffer >= mIsp.buffer_count) return;
    const czcam_buffer& ib = mIsp.buffers[buffer];
    const size_t mapSize = size_t(ib.offset) + ib.size;
    void* p = mmap(nullptr, mapSize, PROT_READ, MAP_SHARED, ib.fd, 0);
    if (p == MAP_FAILED) return;
    syncDmabuf(ib.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    const auto& info = mDevice->info();
    const int field[4] = {mFieldX, mFieldY, mFieldW > 0 ? mFieldW : info.max_size[0],
                          mFieldH > 0 ? mFieldH : info.max_size[1]};
    mFaces.submit(static_cast<const uint8_t*>(p) + ib.offset, ib.stride, mIsp.width, mIsp.height,
                  field);
    syncDmabuf(ib.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    munmap(p, mapSize);
}

float Session::frameMean(int buffer) const {
    if (buffer < 0 || buffer >= mIsp.buffer_count) return 0;
    const czcam_buffer& ib = mIsp.buffers[buffer];
    const size_t mapSize = size_t(ib.offset) + ib.size;
    void* p = mmap(nullptr, mapSize, PROT_READ, MAP_SHARED, ib.fd, 0);
    if (p == MAP_FAILED) return 0;
    syncDmabuf(ib.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    const uint8_t* base = static_cast<const uint8_t*>(p) + ib.offset;
    uint64_t sum = 0, n = 0;
    for (int y = 8; y < mIsp.height; y += 53) {
        const uint8_t* row = base + size_t(y) * ib.stride;
        for (int x = 8; x < mIsp.width; x += 61) {
            sum += row[4 * x] + row[4 * x + 1] + row[4 * x + 2];
            n += 3;
        }
    }
    syncDmabuf(ib.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    munmap(p, mapSize);
    return n ? float(sum) / n : 0;
}

bool Session::retryExposure(std::unique_lock<std::mutex>& l, Request& r, Done& d) {
    constexpr int kMaxTries = 10;
    if (r.heldBuffer >= 0) {
        /*
         * The second candidate of a long exposure. The long frame is the
         * first one after the gap or the one after that (the sensor and
         * the CAMSV do not always agree by one frame); the other is a
         * short, dark one. The brighter of the two is the picture.
         */
        const float mean = frameMean(d.buffer);
        const bool second = mean > r.heldMean * 1.25f + 1.0f;
        ALOGI("frame %d: long exposure candidates %.1f and %.1f: the %s", r.frame, r.heldMean, mean,
              second ? "second" : "first");
        const int drop = second ? r.heldBuffer : d.buffer;
        if (!second) {
            d.buffer = r.heldBuffer;
            d.result = r.heldResult;
        }
        r.heldBuffer = -1;
        l.unlock();
        czcam_release(mCam, drop);
        l.lock();
        mEngineSlots++;
        return false;
    }
    const czcam_result& res = d.result;
    if (res.exposure_us <= 0 || res.analogue_gain <= 0) return false;
    /*
     * A long exposure: the values reported are the ones asked for at once;
     * the frame that has them is the one that took that long to come.
     */
    const bool isLong = r.manualUs > 3 * kFrameDurationNs / 1000;
    const bool took = !isLong || d.gapNs >= r.manualUs * 800;
    /* (a long one by the time alone: at 64 MP the values reported lag a frame behind) */
    const bool matches =
            isLong ? took
                   : std::abs(double(res.exposure_us - r.manualUs)) <=
                                     std::max(0.06 * r.manualUs, 40.0) &&
                             std::abs(res.analogue_gain - r.manualGain) <= 0.08f * r.manualGain;
    if (isLong)
        ALOGI("frame %d try %d: gap %.3f s, sensor time %.3f s, exposure %lld us gain %.2f",
              r.frame, r.tries, d.gapNs / 1e9, res.timestamp_ns / 1e9, (long long)res.exposure_us,
              res.analogue_gain);
    const bool settled = !isLong && r.tries >= 3 && res.exposure_us == r.seenUs &&
                         res.analogue_gain == r.seenGain;
    const bool hold = isLong && matches && mEngineSlots > 0 && !mFlushing && mStreaming;
    if (!hold && (matches || settled || r.tries >= kMaxTries || mFlushing || !mStreaming))
        return false;
    r.tries++;
    r.seenUs = res.exposure_us;
    r.seenGain = res.analogue_gain;
    if (hold) {
        r.heldBuffer = d.buffer;
        r.heldResult = d.result;
        r.heldMean = frameMean(d.buffer);
        mEngineSlots--;
    }
    const uint64_t cookie = d.cookie;
    mInflight.emplace(cookie, std::move(r));
    l.unlock();
    if (!hold) czcam_release(mCam, d.buffer);
    const czcam_controls none = {};
    const int ret = czcam_queue(mCam, cookie, &none);
    l.lock();
    if (!ret) return true;
    ALOGE("engine requeue: %d", ret);
    auto it = mInflight.find(cookie);
    r = std::move(it->second);
    mInflight.erase(it);
    if (r.heldBuffer >= 0) {
        l.unlock();
        czcam_release(mCam, r.heldBuffer);
        l.lock();
        r.heldBuffer = -1;
        mEngineSlots++;
    }
    /* the released buffer stays free: complete the request as failed */
    mEngineSlots++;
    mBarrier = false;
    l.unlock();
    failRequest(r);
    l.lock();
    mIdleCv.notify_all();
    mRequestCv.notify_all();
    return true;
}

void Session::resultLoop() {
    mGpuOk = mGpu.init();
    if (!mGpuOk) ALOGE("no GPU: frames will come back as errors");
    std::unique_lock<std::mutex> l(mLock);
    while (true) {
        mResultCv.wait(l, [this] { return mStopping || !mDone.empty(); });
        if (mDone.empty() && mStopping) break;
        Done d = mDone.front();
        mDone.pop_front();
        auto it = mInflight.find(d.cookie);
        if (it == mInflight.end()) {
            ALOGE("completion for unknown frame %llu", (unsigned long long)d.cookie);
            if (d.buffer >= 0) {
                czcam_release(mCam, d.buffer);
                mEngineSlots++;
                mRequestCv.notify_all();
            }
            continue;
        }
        Request r = std::move(it->second);
        mInflight.erase(it);
        if (r.heldBuffer >= 0 && d.status) {
            /* the second candidate of a long exposure failed: the first it is */
            mEngineSlots++;
            d.status = 0;
            d.buffer = r.heldBuffer;
            d.result = r.heldResult;
            r.heldBuffer = -1;
        } else if (r.manualUs > 0 && !d.status && retryExposure(l, r, d)) {
            continue;
        }
        if (r.manualUs > 0) {
            mBarrier = false;
            if (!d.status)
                ALOGI("frame %d: exposure %lld us gain %.2f after %d frames (asked %lld us, %.2f)",
                      r.frame, (long long)d.result.exposure_us, d.result.analogue_gain,
                      r.tries + 1, (long long)r.manualUs, r.manualGain);
            /*
             * A long exposure is picked by the time it took, and the values
             * the sensor reports with it can still be the frame's before
             * (a bracket of long ones: its fusion weighs by them): the
             * frame has what was asked.
             */
            if (!d.status && r.manualUs > 3 * kFrameDurationNs / 1000) {
                d.result.exposure_us = r.manualUs;
                d.result.analogue_gain = r.manualGain;
            }
        }
        if (d.status) mEngineSlots++;
        l.unlock();
        if (mStarted.exchange(false)) {
            /* a new stream: 3A settles again */
            mFramesSinceStart = 0;
            mPrecaptureFrames = 0;
            mAf = Af::Inactive;
            mAfModeSeen = 0xff;
            mAfPendingLock = false;
        }
        if (d.status)
            failRequest(r);
        else
            completeRequest(r, d);
        l.lock();
        mIdleCv.notify_all();
        mRequestCv.notify_all();
    }
    l.unlock();
    freeScratch();
    mGpu.release();
}

}  // namespace cezanne::camera
