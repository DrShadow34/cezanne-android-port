#pragma once

#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>

#include <HandleImporter.h>
#include <czcam.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "Common.h"
#include "Eis.h"
#include "Faces.h"
#include "Gpu.h"

namespace cezanne::camera {

class Device;

using ::aidl::android::hardware::camera::device::BnCameraDeviceSession;
using ::aidl::android::hardware::camera::device::BufferCache;
using ::aidl::android::hardware::camera::device::CameraOfflineSessionInfo;
using ::aidl::android::hardware::camera::device::CaptureRequest;
using ::aidl::android::hardware::camera::device::HalStream;
using ::aidl::android::hardware::camera::device::ICameraDeviceCallback;
using ::aidl::android::hardware::camera::device::ICameraOfflineSession;
using ::aidl::android::hardware::camera::device::RequestTemplate;
using ::aidl::android::hardware::camera::device::Stream;
using ::aidl::android::hardware::camera::device::StreamConfiguration;
using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::aidl::android::hardware::graphics::common::PixelFormat;

class Session : public BnCameraDeviceSession {
  public:
    Session(Device* device, std::shared_ptr<ICameraDeviceCallback> callback);
    ~Session() override;
    Status initialize();
    bool closed();

    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus configureStreams(const StreamConfiguration& cfg,
                                        std::vector<HalStream>* out) override;
    ndk::ScopedAStatus constructDefaultRequestSettings(RequestTemplate type,
                                                       AidlMetadata* out) override;
    ndk::ScopedAStatus flush() override;
    ndk::ScopedAStatus getCaptureRequestMetadataQueue(
            MQDescriptor<int8_t, SynchronizedReadWrite>* out) override;
    ndk::ScopedAStatus getCaptureResultMetadataQueue(
            MQDescriptor<int8_t, SynchronizedReadWrite>* out) override;
    ndk::ScopedAStatus isReconfigurationRequired(const AidlMetadata& oldParams,
                                                 const AidlMetadata& newParams,
                                                 bool* out) override;
    ndk::ScopedAStatus processCaptureRequest(const std::vector<CaptureRequest>& requests,
                                             const std::vector<BufferCache>& cachesToRemove,
                                             int32_t* count) override;
    ndk::ScopedAStatus signalStreamFlush(const std::vector<int32_t>& streamIds,
                                         int32_t streamConfigCounter) override;
    ndk::ScopedAStatus switchToOffline(const std::vector<int32_t>& streamsToKeep,
                                       CameraOfflineSessionInfo* info,
                                       std::shared_ptr<ICameraOfflineSession>* out) override;
    ndk::ScopedAStatus repeatingRequestEnd(int32_t frameNumber,
                                           const std::vector<int32_t>& streamIds) override;

  private:
    struct StreamInfo {
        Stream stream;
        PixelFormat format;     /* after the override */
    };
    struct Buffer {
        int32_t streamId;
        int64_t bufferId;
        buffer_handle_t handle;
        int acquireFence;       /* -1: none */
    };
    struct Request {
        int32_t frame;
        HalMetadata settings;
        std::vector<Buffer> buffers;
        /* a new manual exposure: the frame must show it (bracketing) */
        int64_t manualUs = 0;
        float manualGain = 0;
        int tries = 0;
        int64_t seenUs = -1;
        float seenGain = -1;
        /* a long exposure's first candidate frame, kept to compare with the next */
        int heldBuffer = -1;
        czcam_result heldResult = {};
        float heldMean = 0;
    };
    struct Done {
        uint64_t cookie;
        int status;
        int buffer;
        czcam_result result;
        int64_t gapNs = 0;      /* since the completion before it */
    };
    struct Scratch {
        int fd = -1;
        uint8_t* map = nullptr;
        size_t size = 0;
        uint32_t stride = 0;
        int width = 0, height = 0;
    };
    enum class Af { Inactive, PassiveScan, PassiveFocused, PassiveUnfocused, ActiveScan,
                    FocusedLocked, NotFocusedLocked };

    static void onComplete(void* user, uint64_t cookie, int status, int buffer,
                           const czcam_result* r);
    void requestLoop();
    void resultLoop();
    void stopThreads();
    void stopEngineLocked(std::unique_lock<std::mutex>& l);
    Status importBuffer(int32_t streamId, int64_t bufferId,
                        const ::aidl::android::hardware::common::NativeHandle& nh,
                        buffer_handle_t* out);
    void freeBuffersLocked(const std::set<int32_t>* keepStreams);
    void controlsFor(const HalMetadata& settings, bool still, czcam_controls* ctl);
    bool manualExposure(const HalMetadata& settings, bool still, int64_t* us, float* gain) const;
    bool retryExposure(std::unique_lock<std::mutex>& l, Request& r, Done& d);
    float frameMean(int buffer) const;
    /* a small copy of an ISP buffer for the face detector */
    void feedFaces(int buffer);
    void failRequest(Request& r);
    void completeRequest(Request& r, const Done& d);
    void update3A(const HalMetadata& settings, const czcam_result& res, HalMetadata* out);
    void cropFor(const HalMetadata& settings, int width, int height, float crop[4]) const;
    Scratch* scratch(int width, int height);
    void freeScratch();
    bool writeJpeg(const Request& r, const Buffer& b, const StreamInfo& si, const Scratch* src,
                   const uint8_t* direct, uint32_t directStride, const Scratch* thumb,
                   const HalMetadata& result);

    Device* mDevice;
    std::shared_ptr<ICameraDeviceCallback> mCallback;
    ::android::hardware::camera::common::helper::HandleImporter mImporter;
    czcam* mCam = nullptr;

    std::mutex mLock;
    std::condition_variable mRequestCv, mResultCv, mIdleCv;
    bool mClosed = false, mStopping = false, mFlushing = false;
    bool mConfigured = false, mStreaming = false;
    czcam_stream mIsp = {};
    /* RAW16: the engine's raw buffers (same index as the ISP's), mapped on demand */
    czcam_stream mRaw = {};
    std::vector<std::pair<void*, size_t>> mRawMaps;
    float mLastGains[2] = {2.0f, 1.8f};     /* red, blue: daylight until the ISP reports */
    /*
     * The sensor mode of the session: the frame time, and the rows of the
     * active array the ISP frame shows (all of them, or the fast mode's
     * middle part).
     */
    int mFast = 0;
    uint32_t mEngineEpoch = 0; /* counts the engine's stops: a buffer released late is not counted */
    int mBurstAsked = 0;     /* the last request's burst mode */
    bool mBurstOnly = false; /* the 60 fps mode above 1080p: all frames in bursts only */
    bool mHighSpeed = false;                /* a constrained high-speed session */

    /*
     * Raw bursts (the app's "true frame rate"): the request's burst mode
     * drives the engine's store. Request thread: burstControl(). Result
     * thread: replayed frames get timestamps that continue the stream's
     * at the frames' own spacing.
     */
    void burstControl(std::unique_lock<std::mutex>& l, int mode, bool recorder);
    int64_t burstBudget() const;
    std::atomic<int64_t> mBurstFirstNs{0}, mBurstLastNs{0};
    /* result thread */
    int64_t mReplayBaseNs = 0, mReplayFirstNs = 0;
    int64_t mLastResultNs = 0;
    int64_t mBurstCheckedNs = 0;            /* the capacity estimate's age */
    int32_t mBurstCapacityMs = 0;
    int64_t mFrameNs = kFrameDurationNs;
    /* first row to last: the share of the frame's time the default mode's readout
     * takes (28.6 of 33.2 ms between the CAMSV's interrupts), assumed for the others */
    int64_t readoutNs() const { return mFrameNs * 86 / 100; }
    int64_t mBootOffsetNs = 0;              /* CLOCK_BOOTTIME - CLOCK_MONOTONIC */
    int mFieldX = 0, mFieldY = 0, mFieldW = 0, mFieldH = 0;
    std::atomic<float> mAutoProduct{0.0f};  /* exposure (us) x gain of the automatic exposure */
    bool fillRaw(int index, buffer_handle_t handle, int w, int h);
    uint32_t mIspGeneration = 0;
    int mEngineSlots = 0;
    std::map<int32_t, StreamInfo> mStreams;
    std::map<std::pair<int32_t, int64_t>, buffer_handle_t> mBuffers;
    std::vector<uintptr_t> mForget;         /* GPU images of freed buffers */
    std::deque<Request> mQueue;              /* waiting for the engine */
    std::map<uint64_t, Request> mInflight;   /* in the engine, by frame */
    std::deque<Done> mDone;
    HalMetadata mLastSettings;
    std::thread mRequestThread, mResultThread;
    /*
     * The callbacks to the camera service (binder calls, 1-3 ms each) go
     * out on their own thread, in the order queued: the result thread is
     * on the next frame meanwhile.
     */
    struct Outgoing {
        std::vector<::aidl::android::hardware::camera::device::NotifyMsg> msgs;
        std::vector<::aidl::android::hardware::camera::device::CaptureResult> results;
        /*
         * A frame whose buffers the GPU is still writing: the sender
         * waits for the fence, gives the ISP buffer (read by those
         * passes) back to the engine, then sends. The result thread is
         * on the next frame meanwhile: waiting itself, behind the ISP's
         * pass for the frame after, it was what held 3840x2160 under 60.
         */
        int fence = -1;
        int ispBuffer = -1;
        uint32_t engineEpoch = 0;
    };
    void send(Outgoing o);
    void sendLoop();
    void drainSend();
    std::mutex mSendLock;
    std::condition_variable mSendCv, mSendIdleCv;
    std::deque<Outgoing> mSend;
    bool mSending = false, mSendStop = false;
    std::thread mSendThread;

    /* request thread: what the engine was last told */
    int mSentAfMode = -1;
    int mSentWindow[4] = {-1, -1, -1, -1};
    float mSentLens = -1.0f;
    int64_t mSentExposureUs = -1;           /* 0: automatic */
    int64_t mLastDoneNs = 0;                /* the last frame's completion, steady clock */
    float mSentGain = -1.0f;
    float mSentEv = -100.0f;
    int mSentAeLock = -1, mSentAwbLock = -1;
    int mSentLook[4] = {-1, -1, -1, -1}; /* style, tone, denoise, sharpen as last sent */
    int mTorch = 0;
    /* still flash: requests left with the LED on (request thread), and whether
     * the scene was dark without it (result thread) */
    std::atomic<int> mFlashHold{0};
    std::atomic<bool> mDark{false};
    static constexpr int kFlashPrecaptureMax = 150;  /* ~5 s without a still */
    static constexpr int kFlashAfterStill = 6;
    static constexpr int kFlashAfterCancel = 75;   /* ~2.5 s for stills still to come */
    /*
     * The precapture with the flash: until the exposure stands still. The
     * automatic exposure moves every fourth frame (x 0.7 a step: from the
     * dark's gain 64 to 1 in some 50 frames), so 8 frames without a change;
     * this many frames at most.
     */
    static constexpr int kFlashSettleFrames = 8;
    static constexpr int kFlashSettleMax = 90;
    float mFlashProduct = 0;
    int mFlashSteady = 0;
    static constexpr int64_t kDarkExposureUs = 30000;
    /* 6 fired the auto flash in a room at ~300 lux (user, 2026-11-18; the gain there is
     * about 7 at the longest exposure): 24 is roughly a quarter of that light */
    static constexpr float kDarkGain = 24.0f;
    /* a request with a new manual exposure is in the engine: nothing after
     * it until a frame shows the exposure (results stay in order) */
    bool mBarrier = false;
    std::atomic<bool> mAfLocked{false};
    std::atomic<bool> mStarted{false};

    /* result thread */
    Gpu mGpu;
    Faces mFaces;   /* face rectangles, running with the first request that asks for them */
    Eis mEis;   /* video stabilisation, on with the first request that asks for it */
    /* the process's threads on the big cores (a 60 / 120 fps stream) or on all again */
    void placeThreads(bool big);
    bool mOnBig = false;
    bool mGpuOk = false;
    bool mGpuNv12 = true;                   /* until the GPU refuses an NV12 buffer's planes */
    uint32_t mGpuGeneration = 0;
    std::map<std::pair<int, int>, Scratch> mScratch;
    int64_t mFramesSinceStart = 0;
    int mPrecaptureFrames = 0;
    Af mAf = Af::Inactive;
    Af mAfLogged = Af::Inactive;
    uint8_t mAfModeSeen = 0xff;
    int mAfEngineSeen = CZCAM_AF_IDLE;
    bool mAfPendingLock = false, mAfScanSeen = false;
    int mAfScanFrames = 0;
};

}  // namespace cezanne::camera
