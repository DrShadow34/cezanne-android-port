/*
 * Codec2 video decoders on cezanne-vdec through czvd (FFmpeg + VA-API).
 *
 * The input (Annex B for H.264 / HEVC, out-of-band parameter sets as
 * packets of their own) goes to FFmpeg with the work's frame index as its
 * timestamp; each decoded frame comes back with the index of the work it
 * belongs to (in display order) and is copied into a graphic block of the
 * output pool (YV12, or P010 for 10-bit streams when the client takes it).
 * Works wait in SimpleC2Component's pending list until their frame comes;
 * the input is released as soon as FFmpeg has copied it.
 */
#define LOG_TAG "cezanne.c2.decoder"

#include "DecodeComponent.h"

#include <C2Debug.h>
#include <C2PlatformSupport.h>
#include <Codec2CommonUtils.h>
#include <Codec2Mapper.h>
#include <libyuv.h>
#include <log/log.h>
#include <media/stagefright/foundation/ColorUtils.h>
#include <media/stagefright/foundation/MediaDefs.h>
#include <system/graphics.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace cezanne::codec2 {

using namespace ::android;

namespace {

constexpr uint32_t kMinInputBufferSize = 2 * 1024 * 1024;
constexpr uint32_t kMaxOutputDelay = 34;
/* works may wait this much beyond the decoder's reorder depth before they
 * are taken for frames the decoder dropped */
constexpr size_t kPendingSlack = 8;

uint32_t defaultDelay(int codec) {
    return codec == CZVD_H264 || codec == CZVD_HEVC ? 8 : 4;
}

bool tenBitCapable(int codec) {
    return codec == CZVD_HEVC || codec == CZVD_VP9 || codec == CZVD_AV1;
}

void fillEmptyWork(const std::unique_ptr<C2Work>& work) {
    uint32_t flags = 0;
    if (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) flags |= C2FrameData::FLAG_END_OF_STREAM;
    work->worklets.front()->output.flags = (C2FrameData::flags_t)flags;
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    work->workletsProcessed = 1u;
}

}  // namespace

const std::vector<CodecInfo>& decoders() {
    static const std::vector<CodecInfo> kDecoders = {
            {"c2.cezanne.avc.decoder", MEDIA_MIMETYPE_VIDEO_AVC, CZVD_H264},
            {"c2.cezanne.hevc.decoder", MEDIA_MIMETYPE_VIDEO_HEVC, CZVD_HEVC},
            {"c2.cezanne.vp8.decoder", MEDIA_MIMETYPE_VIDEO_VP8, CZVD_VP8},
            {"c2.cezanne.vp9.decoder", MEDIA_MIMETYPE_VIDEO_VP9, CZVD_VP9},
            {"c2.cezanne.av1.decoder", MEDIA_MIMETYPE_VIDEO_AV1, CZVD_AV1},
    };
    return kDecoders;
}

class DecodeComponent::IntfImpl : public SimpleInterface<void>::BaseParams {
  public:
    IntfImpl(const std::shared_ptr<C2ReflectorHelper>& helper, const CodecInfo& info)
        : SimpleInterface<void>::BaseParams(helper, info.name, C2Component::KIND_DECODER,
                                            C2Component::DOMAIN_VIDEO, info.mediaType) {
        noPrivateBuffers();
        noInputReferences();
        noOutputReferences();
        noInputLatency();
        noTimeStretch();

        addParameter(DefineParam(mActualOutputDelay, C2_PARAMKEY_OUTPUT_DELAY)
                             .withDefault(new C2PortActualDelayTuning::output(
                                     defaultDelay(info.codec)))
                             .withFields({C2F(mActualOutputDelay, value).inRange(0, kMaxOutputDelay)})
                             .withSetter(Setter<decltype(*mActualOutputDelay)>::StrictValueWithNoDeps)
                             .build());

        addParameter(DefineParam(mAttrib, C2_PARAMKEY_COMPONENT_ATTRIBUTES)
                             .withConstValue(new C2ComponentAttributesSetting(
                                     C2Component::ATTRIB_IS_TEMPORAL))
                             .build());

        const uint32_t maxSide = info.codec == CZVD_VP8 ? 2048 : 4096;
        addParameter(DefineParam(mSize, C2_PARAMKEY_PICTURE_SIZE)
                             .withDefault(new C2StreamPictureSizeInfo::output(0u, 320, 240))
                             .withFields({
                                     C2F(mSize, width).inRange(2, maxSide, 2),
                                     C2F(mSize, height).inRange(2, maxSide, 2),
                             })
                             .withSetter(SizeSetter)
                             .build());

        addParameter(DefineParam(mMaxSize, C2_PARAMKEY_MAX_PICTURE_SIZE)
                             .withDefault(new C2StreamMaxPictureSizeTuning::output(0u, 320, 240))
                             .withFields({
                                     C2F(mSize, width).inRange(2, maxSide, 2),
                                     C2F(mSize, height).inRange(2, maxSide, 2),
                             })
                             .withSetter(MaxPictureSizeSetter, mSize)
                             .build());

        addProfileLevel(info.codec);

        addParameter(DefineParam(mMaxInputSize, C2_PARAMKEY_INPUT_MAX_BUFFER_SIZE)
                             .withDefault(new C2StreamMaxBufferSizeInfo::input(0u, kMinInputBufferSize))
                             .withFields({C2F(mMaxInputSize, value).any()})
                             .calculatedAs(MaxInputSizeSetter, mMaxSize)
                             .build());

        std::shared_ptr<C2StreamColorInfo::output> colorInfo = C2StreamColorInfo::output::AllocShared(
                {C2ChromaOffsetStruct::ITU_YUV_420_0()}, 0u, 8u /* bitDepth */, C2Color::YUV_420);
        helper->addStructDescriptors<C2ChromaOffsetStruct>();
        addParameter(DefineParam(mColorInfo, C2_PARAMKEY_CODED_COLOR_INFO)
                             .withConstValue(colorInfo)
                             .build());

        // HDR10: the container's mastering display / content light level reach the
        // output buffers through this parameter (the framework sets it), and with
        // it the 10-bit profiles are listed as their HDR10 variants
        C2HdrStaticMetadataStruct defaultStaticInfo{};
        helper->addStructDescriptors<C2MasteringDisplayColorVolumeStruct, C2ColorXyStruct>();
        addParameter(DefineParam(mHdrStaticInfo, C2_PARAMKEY_HDR_STATIC_INFO)
                             .withDefault(new C2StreamHdrStaticInfo::output(0u, defaultStaticInfo))
                             .withFields({C2F(mHdrStaticInfo, mastering.red.x).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.red.y).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.green.x).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.green.y).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.blue.x).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.blue.y).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.white.x).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.white.y).inRange(0, 1),
                                          C2F(mHdrStaticInfo, mastering.maxLuminance).inRange(0, 65535),
                                          C2F(mHdrStaticInfo, mastering.minLuminance).inRange(0, 6.5535),
                                          C2F(mHdrStaticInfo, maxCll).inRange(0, 0xFFFF),
                                          C2F(mHdrStaticInfo, maxFall).inRange(0, 0xFFFF)})
                             .withSetter(HdrStaticInfoSetter)
                             .build());

        addParameter(DefineParam(mDefaultColorAspects, C2_PARAMKEY_DEFAULT_COLOR_ASPECTS)
                             .withDefault(new C2StreamColorAspectsTuning::output(
                                     0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                                     C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                             .withFields(aspectFields(mDefaultColorAspects))
                             .withSetter(AspectsSetter<C2StreamColorAspectsTuning::output>)
                             .build());

        addParameter(DefineParam(mCodedColorAspects, C2_PARAMKEY_VUI_COLOR_ASPECTS)
                             .withDefault(new C2StreamColorAspectsInfo::input(
                                     0u, C2Color::RANGE_LIMITED, C2Color::PRIMARIES_UNSPECIFIED,
                                     C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                             .withFields(aspectFields(mCodedColorAspects))
                             .withSetter(AspectsSetter<C2StreamColorAspectsInfo::input>)
                             .build());

        addParameter(DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
                             .withDefault(new C2StreamColorAspectsInfo::output(
                                     0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                                     C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
                             .withFields(aspectFields(mColorAspects))
                             .withSetter(ColorAspectsSetter, mDefaultColorAspects, mCodedColorAspects)
                             .build());

        std::vector<uint32_t> pixelFormats = {HAL_PIXEL_FORMAT_YCBCR_420_888};
        if (tenBitCapable(info.codec)) {
            if (isHalPixelFormatSupported((AHardwareBuffer_Format)HAL_PIXEL_FORMAT_YCBCR_P010))
                pixelFormats.push_back(HAL_PIXEL_FORMAT_YCBCR_P010);
            /* "surface" output has to be told apart to pick 10-bit there */
            pixelFormats.push_back(HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED);
        }
        addParameter(DefineParam(mPixelFormat, C2_PARAMKEY_PIXEL_FORMAT)
                             .withDefault(new C2StreamPixelFormatInfo::output(
                                     0u, HAL_PIXEL_FORMAT_YCBCR_420_888))
                             .withFields({C2F(mPixelFormat, value).oneOf(pixelFormats)})
                             .withSetter((Setter<decltype(*mPixelFormat)>::StrictValueWithNoDeps))
                             .build());
    }

    static C2R SizeSetter(bool, const C2P<C2StreamPictureSizeInfo::output>& oldMe,
                          C2P<C2StreamPictureSizeInfo::output>& me) {
        C2R res = C2R::Ok();
        if (!me.F(me.v.width).supportsAtAll(me.v.width)) {
            res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
            me.set().width = oldMe.v.width;
        }
        if (!me.F(me.v.height).supportsAtAll(me.v.height)) {
            res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
            me.set().height = oldMe.v.height;
        }
        return res;
    }

    static C2R MaxPictureSizeSetter(bool, C2P<C2StreamMaxPictureSizeTuning::output>& me,
                                    const C2P<C2StreamPictureSizeInfo::output>& size) {
        me.set().width = c2_min(c2_max(me.v.width, size.v.width), 4096u);
        me.set().height = c2_min(c2_max(me.v.height, size.v.height), 4096u);
        return C2R::Ok();
    }

    static C2R MaxInputSizeSetter(bool, C2P<C2StreamMaxBufferSizeInfo::input>& me,
                                  const C2P<C2StreamMaxPictureSizeTuning::output>& maxSize) {
        /* a compression ratio of 2 at least (as AOSP's decoders) */
        me.set().value = c2_max((((maxSize.v.width + 63) / 64) * ((maxSize.v.height + 63) / 64) * 3072),
                                kMinInputBufferSize);
        return C2R::Ok();
    }

    static C2R ProfileLevelSetter(bool, C2P<C2StreamProfileLevelInfo::input>&,
                                  const C2P<C2StreamPictureSizeInfo::output>&) {
        return C2R::Ok();
    }

    template <typename T>
    static C2R AspectsSetter(bool, C2P<T>& me) {
        if (me.v.range > C2Color::RANGE_OTHER) me.set().range = C2Color::RANGE_OTHER;
        if (me.v.primaries > C2Color::PRIMARIES_OTHER) me.set().primaries = C2Color::PRIMARIES_OTHER;
        if (me.v.transfer > C2Color::TRANSFER_OTHER) me.set().transfer = C2Color::TRANSFER_OTHER;
        if (me.v.matrix > C2Color::MATRIX_OTHER) me.set().matrix = C2Color::MATRIX_OTHER;
        return C2R::Ok();
    }

    static C2R HdrStaticInfoSetter(bool, C2P<C2StreamHdrStaticInfo::output>&) { return C2R::Ok(); }

    static C2R ColorAspectsSetter(bool, C2P<C2StreamColorAspectsInfo::output>& me,
                                  const C2P<C2StreamColorAspectsTuning::output>& def,
                                  const C2P<C2StreamColorAspectsInfo::input>& coded) {
        /* coded values where the stream gives them, else the client's defaults */
        me.set().range = coded.v.range == C2Color::RANGE_UNSPECIFIED ? def.v.range : coded.v.range;
        me.set().primaries =
                coded.v.primaries == C2Color::PRIMARIES_UNSPECIFIED ? def.v.primaries : coded.v.primaries;
        me.set().transfer =
                coded.v.transfer == C2Color::TRANSFER_UNSPECIFIED ? def.v.transfer : coded.v.transfer;
        me.set().matrix = coded.v.matrix == C2Color::MATRIX_UNSPECIFIED ? def.v.matrix : coded.v.matrix;
        return C2R::Ok();
    }

    std::shared_ptr<C2StreamColorAspectsInfo::output> getColorAspects_l() { return mColorAspects; }
    std::shared_ptr<C2StreamPixelFormatInfo::output> getPixelFormat_l() { return mPixelFormat; }
    std::shared_ptr<C2PortActualDelayTuning::output> getOutputDelay_l() { return mActualOutputDelay; }

  private:
    template <typename P>
    static std::vector<C2ParamFieldValues> aspectFields(const std::shared_ptr<P>& p) {
        return {
                C2F(p, range).inRange(C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                C2F(p, primaries).inRange(C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                C2F(p, transfer).inRange(C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                C2F(p, matrix).inRange(C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER),
        };
    }

    void addProfileLevel(int codec) {
        std::vector<uint32_t> profiles;
        std::vector<uint32_t> levels;
        switch (codec) {
            case CZVD_H264:
                profiles = {C2Config::PROFILE_AVC_CONSTRAINED_BASELINE, C2Config::PROFILE_AVC_BASELINE, C2Config::PROFILE_AVC_MAIN,
                            C2Config::PROFILE_AVC_CONSTRAINED_HIGH, C2Config::PROFILE_AVC_PROGRESSIVE_HIGH,
                            C2Config::PROFILE_AVC_HIGH};
                levels = {C2Config::LEVEL_AVC_1,   C2Config::LEVEL_AVC_1B,  C2Config::LEVEL_AVC_1_1, C2Config::LEVEL_AVC_1_2, C2Config::LEVEL_AVC_1_3,
                          C2Config::LEVEL_AVC_2,   C2Config::LEVEL_AVC_2_1, C2Config::LEVEL_AVC_2_2, C2Config::LEVEL_AVC_3,   C2Config::LEVEL_AVC_3_1,
                          C2Config::LEVEL_AVC_3_2, C2Config::LEVEL_AVC_4,   C2Config::LEVEL_AVC_4_1, C2Config::LEVEL_AVC_4_2, C2Config::LEVEL_AVC_5,
                          C2Config::LEVEL_AVC_5_1, C2Config::LEVEL_AVC_5_2};
                break;
            case CZVD_HEVC:
                profiles = {C2Config::PROFILE_HEVC_MAIN, C2Config::PROFILE_HEVC_MAIN_STILL, C2Config::PROFILE_HEVC_MAIN_10};
                levels = {C2Config::LEVEL_HEVC_MAIN_1,   C2Config::LEVEL_HEVC_MAIN_2,   C2Config::LEVEL_HEVC_MAIN_2_1,
                          C2Config::LEVEL_HEVC_MAIN_3,   C2Config::LEVEL_HEVC_MAIN_3_1, C2Config::LEVEL_HEVC_MAIN_4,
                          C2Config::LEVEL_HEVC_MAIN_4_1, C2Config::LEVEL_HEVC_MAIN_5,   C2Config::LEVEL_HEVC_MAIN_5_1,
                          C2Config::LEVEL_HEVC_MAIN_5_2, C2Config::LEVEL_HEVC_HIGH_4,   C2Config::LEVEL_HEVC_HIGH_4_1,
                          C2Config::LEVEL_HEVC_HIGH_5,   C2Config::LEVEL_HEVC_HIGH_5_1, C2Config::LEVEL_HEVC_HIGH_5_2};
                break;
            case CZVD_VP8:
                profiles = {C2Config::PROFILE_VP8_0};
                levels = {C2Config::LEVEL_UNUSED};
                break;
            case CZVD_VP9:
                profiles = {C2Config::PROFILE_VP9_0, C2Config::PROFILE_VP9_2};
                levels = {C2Config::LEVEL_VP9_1, C2Config::LEVEL_VP9_1_1, C2Config::LEVEL_VP9_2, C2Config::LEVEL_VP9_2_1, C2Config::LEVEL_VP9_3,
                          C2Config::LEVEL_VP9_3_1, C2Config::LEVEL_VP9_4, C2Config::LEVEL_VP9_4_1, C2Config::LEVEL_VP9_5, C2Config::LEVEL_VP9_5_1,
                          C2Config::LEVEL_VP9_5_2};
                break;
            default:
                profiles = {C2Config::PROFILE_AV1_0};
                levels = {C2Config::LEVEL_AV1_2,   C2Config::LEVEL_AV1_2_1, C2Config::LEVEL_AV1_2_2, C2Config::LEVEL_AV1_2_3, C2Config::LEVEL_AV1_3,
                          C2Config::LEVEL_AV1_3_1, C2Config::LEVEL_AV1_3_2, C2Config::LEVEL_AV1_3_3, C2Config::LEVEL_AV1_4,   C2Config::LEVEL_AV1_4_1,
                          C2Config::LEVEL_AV1_4_2, C2Config::LEVEL_AV1_4_3, C2Config::LEVEL_AV1_5,   C2Config::LEVEL_AV1_5_1};
                break;
        }
        addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                             .withDefault(new C2StreamProfileLevelInfo::input(
                                     0u, (C2Config::profile_t)profiles.front(),
                                     (C2Config::level_t)levels.back()))
                             .withFields({
                                     C2F(mProfileLevel, profile).oneOf(profiles),
                                     C2F(mProfileLevel, level).oneOf(levels),
                             })
                             .withSetter(ProfileLevelSetter, mSize)
                             .build());
    }

    std::shared_ptr<C2PortActualDelayTuning::output> mActualOutputDelay;
    std::shared_ptr<C2StreamPictureSizeInfo::output> mSize;
    std::shared_ptr<C2StreamMaxPictureSizeTuning::output> mMaxSize;
    std::shared_ptr<C2StreamProfileLevelInfo::input> mProfileLevel;
    std::shared_ptr<C2StreamMaxBufferSizeInfo::input> mMaxInputSize;
    std::shared_ptr<C2StreamColorInfo::output> mColorInfo;
    std::shared_ptr<C2StreamColorAspectsTuning::output> mDefaultColorAspects;
    std::shared_ptr<C2StreamColorAspectsInfo::input> mCodedColorAspects;
    std::shared_ptr<C2StreamColorAspectsInfo::output> mColorAspects;
    std::shared_ptr<C2StreamPixelFormatInfo::output> mPixelFormat;
    std::shared_ptr<C2StreamHdrStaticInfo::output> mHdrStaticInfo;
};

std::shared_ptr<DecodeComponent::IntfImpl> DecodeComponent::makeIntf(
        const CodecInfo& info, const std::shared_ptr<C2ReflectorHelper>& helper) {
    return std::make_shared<IntfImpl>(helper, info);
}

std::shared_ptr<C2ComponentInterface> DecodeComponent::makeInterface(
        const CodecInfo& info, c2_node_id_t id, const std::shared_ptr<C2ReflectorHelper>& helper) {
    return std::make_shared<SimpleInterface<IntfImpl>>(info.name, id, makeIntf(info, helper));
}

DecodeComponent::DecodeComponent(const CodecInfo& info, c2_node_id_t id,
                                 const std::shared_ptr<IntfImpl>& intfImpl)
    : SimpleC2Component(std::make_shared<SimpleInterface<IntfImpl>>(info.name, id, intfImpl)),
      mInfo(info),
      mIntf(intfImpl) {}

DecodeComponent::~DecodeComponent() {
    onRelease();
}

c2_status_t DecodeComponent::onInit() {
    mDec = czvd_open(mInfo.codec);
    if (!mDec) {
        ALOGE("%s: no decoder", mInfo.name);
        return C2_CORRUPTED;
    }
    resetState();
    return C2_OK;
}

void DecodeComponent::resetState() {
    mPending.clear();
    mSignalledError = false;
    mSignalledOutputEos = false;
    mInputSinceFlush = false;
    mRateCount = 0;
}

c2_status_t DecodeComponent::onStop() {
    if (mDec) czvd_flush(mDec);
    resetState();
    return C2_OK;
}

void DecodeComponent::onReset() {
    (void)onStop();
}

void DecodeComponent::onRelease() {
    if (mDec) {
        czvd_close(mDec);
        mDec = nullptr;
    }
}

c2_status_t DecodeComponent::onFlush_sm() {
    if (mDec) czvd_flush(mDec);
    resetState();
    return C2_OK;
}

void DecodeComponent::finishIndex(uint64_t index, const std::unique_ptr<C2Work>& work,
                                  std::shared_ptr<C2Buffer> buffer,
                                  std::vector<std::unique_ptr<C2Param>> updates) {
    auto shared = std::make_shared<std::vector<std::unique_ptr<C2Param>>>(std::move(updates));
    auto fill = [buffer, shared](const std::unique_ptr<C2Work>& w) {
        uint32_t flags = 0;
        if (w->input.flags & C2FrameData::FLAG_END_OF_STREAM) flags |= C2FrameData::FLAG_END_OF_STREAM;
        w->worklets.front()->output.flags = (C2FrameData::flags_t)flags;
        w->worklets.front()->output.buffers.clear();
        if (buffer) w->worklets.front()->output.buffers.push_back(buffer);
        w->worklets.front()->output.ordinal = w->input.ordinal;
        for (const auto& p : *shared) w->worklets.front()->output.configUpdate.push_back(C2Param::Copy(*p));
        w->workletsProcessed = 1u;
    };
    if (work && work->input.ordinal.frameIndex.peeku() == index && !work->workletsProcessed)
        fill(work);
    else
        finish(index, fill);
}

void DecodeComponent::finishAllPending(const std::unique_ptr<C2Work>& work) {
    std::map<uint64_t, bool> pending;
    pending.swap(mPending);
    for (const auto& [index, unused] : pending) {
        if (work && work->input.ordinal.frameIndex.peeku() == index) continue;
        finishIndex(index, nullptr, nullptr, {});
    }
}

static void copyPlane8(uint8_t* dst, int dstStep, int dstStride, const uint8_t* src, int srcStep,
                       int srcStride, int width, int height, int shift16) {
    for (int y = 0; y < height; y++) {
        uint8_t* d = dst + (size_t)y * dstStride;
        const uint8_t* s = src + (size_t)y * srcStride;
        if (shift16 >= 0) {
            const uint16_t* s16 = reinterpret_cast<const uint16_t*>(s);
            for (int x = 0; x < width; x++) d[x * dstStep] = s16[x * srcStep] >> shift16;
        } else if (dstStep == 1 && srcStep == 1) {
            memcpy(d, s, width);
        } else {
            for (int x = 0; x < width; x++) d[x * dstStep] = s[x * srcStep];
        }
    }
}

static void copyPlane16(uint8_t* dst, int dstStep, int dstStride, const uint8_t* src, int srcStep,
                        int srcStride, int width, int height, int shiftUp) {
    for (int y = 0; y < height; y++) {
        uint16_t* d = reinterpret_cast<uint16_t*>(dst + (size_t)y * dstStride);
        const uint16_t* s = reinterpret_cast<const uint16_t*>(src + (size_t)y * srcStride);
        if (!shiftUp && dstStep == 1 && srcStep == 1)
            memcpy(d, s, width * 2);
        else
            for (int x = 0; x < width; x++) d[x * dstStep] = s[x * srcStep] << shiftUp;
    }
}

/*
 * A picture's rows copied by a few threads, in bands of kBandRows rows of
 * luma with their chroma: one thread took 5 ms for 3840x2160, a third of a
 * frame at 60 a second. The helpers stay; whoever is free takes the next
 * band. One picture at a time has them, a second decoder copies alone.
 */
class Bands {
  public:
    static constexpr int kBandRows = 64;

    /* fn(y0, y1): luma rows, y0 even */
    static void run(int rows, const std::function<void(int, int)>& fn) {
        const int bands = (rows + kBandRows - 1) / kBandRows;
        Job job = {&fn, rows, bands, {0}};
        std::unique_lock<std::mutex> owner(sOwner, std::try_to_lock);
        if (bands < 8 || !owner.owns_lock()) {
            work(job);
            return;
        }
        {
            std::lock_guard<std::mutex> l(sLock);
            for (; sThreads < kHelpers; sThreads++) std::thread(helper).detach();
            sJob = &job;
            sGeneration++;
        }
        sWake.notify_all();
        work(job);
        std::unique_lock<std::mutex> l(sLock);
        sJob = nullptr;
        sIdle.wait(l, [] { return !sActive; });
    }

  private:
    struct Job {
        const std::function<void(int, int)>* fn;
        int rows, bands;
        std::atomic<int> next;
    };
    static constexpr int kHelpers = 3;

    static void work(Job& job) {
        for (int b; (b = job.next.fetch_add(1)) < job.bands;)
            (*job.fn)(b * kBandRows, std::min(job.rows, (b + 1) * kBandRows));
    }
    static void helper() {
        unsigned seen = 0;
        std::unique_lock<std::mutex> l(sLock);
        while (true) {
            sWake.wait(l, [&] { return sJob && sGeneration != seen; });
            seen = sGeneration;
            Job* job = sJob;
            sActive++;
            l.unlock();
            work(*job);
            l.lock();
            if (!--sActive) sIdle.notify_one();
        }
    }

    static inline std::mutex sLock, sOwner;
    static inline std::condition_variable sWake, sIdle;
    static inline Job* sJob = nullptr;
    static inline unsigned sGeneration = 0, sActive = 0;
    static inline int sThreads = 0;
};

/* the decoded frame into the block's layout (planar or semi-planar, 8 or 16 bits) */
static bool copyFrame(const czvd_frame& f, C2GraphicView& view) {
    const C2PlanarLayout layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3) return false;
    uint8_t* dst[3] = {view.data()[C2PlanarLayout::PLANE_Y], view.data()[C2PlanarLayout::PLANE_U],
                       view.data()[C2PlanarLayout::PLANE_V]};
    const C2PlaneInfo* pl[3] = {&layout.planes[C2PlanarLayout::PLANE_Y],
                                &layout.planes[C2PlanarLayout::PLANE_U],
                                &layout.planes[C2PlanarLayout::PLANE_V]};
    const int w = f.width, h = f.height, cw = (w + 1) / 2, ch = (h + 1) / 2;
    const bool dst16 = pl[0]->allocatedDepth > 8;
    const int bytes = dst16 ? 2 : 1;
    const bool semi = f.format == CZVD_NV12 || f.format == CZVD_P010;
    const bool src16 = f.format == CZVD_P010 || f.format == CZVD_I420P10;
    /* source samples: P010 holds the value in the top bits, I420P10 in the low ones */
    const bool srcHigh = f.format == CZVD_P010;

    /* the common case quickly: 8-bit NV12 / I420 into planar YV12 / I420 */
    if (!dst16 && !src16 && pl[1]->colInc == 1 && pl[2]->colInc == 1) {
        Bands::run(h, [&](int y0, int y1) {
            const int c0 = y0 / 2;
            if (semi)
                libyuv::NV12ToI420(f.data[0] + (size_t)y0 * f.stride[0], f.stride[0],
                                   f.data[1] + (size_t)c0 * f.stride[1], f.stride[1],
                                   dst[0] + (ptrdiff_t)y0 * pl[0]->rowInc, pl[0]->rowInc,
                                   dst[1] + (ptrdiff_t)c0 * pl[1]->rowInc, pl[1]->rowInc,
                                   dst[2] + (ptrdiff_t)c0 * pl[2]->rowInc, pl[2]->rowInc, w,
                                   y1 - y0);
            else
                libyuv::I420Copy(f.data[0] + (size_t)y0 * f.stride[0], f.stride[0],
                                 f.data[1] + (size_t)c0 * f.stride[1], f.stride[1],
                                 f.data[2] + (size_t)c0 * f.stride[2], f.stride[2],
                                 dst[0] + (ptrdiff_t)y0 * pl[0]->rowInc, pl[0]->rowInc,
                                 dst[1] + (ptrdiff_t)c0 * pl[1]->rowInc, pl[1]->rowInc,
                                 dst[2] + (ptrdiff_t)c0 * pl[2]->rowInc, pl[2]->rowInc, w,
                                 y1 - y0);
        });
        return true;
    }

    Bands::run(h, [&](int y0, int y1) {
        for (int p = 0; p < 3; p++) {
            const int pw = p ? cw : w;
            const int r0 = p ? y0 / 2 : y0, r1 = p ? std::min(ch, (y1 + 1) / 2) : y1;
            const int srcStride = semi && p ? f.stride[1] : f.stride[p];
            const uint8_t* src =
                    (semi && p ? f.data[1] + (p - 1) * (src16 ? 2 : 1) : f.data[p]) +
                    (size_t)r0 * srcStride;
            uint8_t* d0 = dst[p] + (ptrdiff_t)r0 * pl[p]->rowInc;
            const int srcStep = semi && p ? 2 : 1;
            const int dstStep = pl[p]->colInc / bytes;
            if (!dst16) {
                /* 16 -> 8 bits: P010 >> 8, I420P10 >> 2; 8 -> 8: copy */
                copyPlane8(d0, dstStep, pl[p]->rowInc, src, srcStep, srcStride, pw, r1 - r0,
                           src16 ? (srcHigh ? 8 : 2) : -1);
            } else if (src16) {
                /* P010 out: the value in the top 10 bits */
                copyPlane16(d0, dstStep, pl[p]->rowInc, src, srcStep, srcStride, pw, r1 - r0,
                            srcHigh ? 0 : 6);
            } else {
                for (int y = 0; y < r1 - r0; y++) {
                    uint16_t* d = reinterpret_cast<uint16_t*>(d0 + (ptrdiff_t)y * pl[p]->rowInc);
                    const uint8_t* s = src + (size_t)y * srcStride;
                    for (int x = 0; x < pw; x++) d[x * dstStep] = s[x * srcStep] << 8;
                }
            }
        }
    });
    return true;
}

bool DecodeComponent::outputFrame(const std::shared_ptr<C2BlockPool>& pool, const czvd_frame& f,
                                  const std::unique_ptr<C2Work>& work) {
    std::vector<std::unique_ptr<C2Param>> updates;
    const uint64_t index = static_cast<uint64_t>(f.pts);

    if ((uint32_t)f.width != mWidth || (uint32_t)f.height != mHeight) {
        mWidth = f.width;
        mHeight = f.height;
        C2StreamPictureSizeInfo::output size(0u, mWidth, mHeight);
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        if (mIntf->config({&size}, C2_MAY_BLOCK, &failures) != C2_OK) {
            ALOGE("%s: size %ux%u refused", mInfo.name, mWidth, mHeight);
            return false;
        }
        updates.push_back(C2Param::Copy(size));
        ALOGI("%s: %ux%u (%s)", mInfo.name, mWidth, mHeight, f.hw ? "hardware" : "software");
    }

    /* colour from the stream */
    const int colour[4] = {f.range, f.primaries, f.transfer, f.matrix};
    if (memcmp(colour, mColour, sizeof(colour))) {
        memcpy(mColour, colour, sizeof(colour));
        ColorAspects sf;
        ColorUtils::convertIsoColorAspectsToCodecAspects(f.primaries, f.transfer, f.matrix,
                                                         f.range == 2, sf);
        C2StreamColorAspectsInfo::input coded(0u);
        if (f.range == 0 && f.primaries == 2 && f.transfer == 2 && f.matrix == 2) {
            coded.range = C2Color::RANGE_UNSPECIFIED;
            coded.primaries = C2Color::PRIMARIES_UNSPECIFIED;
            coded.transfer = C2Color::TRANSFER_UNSPECIFIED;
            coded.matrix = C2Color::MATRIX_UNSPECIFIED;
        } else {
            if (!C2Mapper::map(sf.mRange, &coded.range)) coded.range = C2Color::RANGE_UNSPECIFIED;
            if (!C2Mapper::map(sf.mPrimaries, &coded.primaries))
                coded.primaries = C2Color::PRIMARIES_UNSPECIFIED;
            if (!C2Mapper::map(sf.mTransfer, &coded.transfer))
                coded.transfer = C2Color::TRANSFER_UNSPECIFIED;
            if (!C2Mapper::map(sf.mMatrixCoeffs, &coded.matrix))
                coded.matrix = C2Color::MATRIX_UNSPECIFIED;
        }
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        (void)mIntf->config({&coded}, C2_MAY_BLOCK, &failures);
        IntfImpl::Lock lock = mIntf->lock();
        updates.push_back(C2Param::Copy(*mIntf->getColorAspects_l()));
    }

    /* the pixel format: 10-bit streams as P010 where the client takes it */
    uint32_t format = HAL_PIXEL_FORMAT_YV12;
    if (f.format == CZVD_P010 || f.format == CZVD_I420P10) {
        IntfImpl::Lock lock = mIntf->lock();
        if (mIntf->getPixelFormat_l()->value != HAL_PIXEL_FORMAT_YCBCR_420_888)
            format = getHalPixelFormatForBitDepth10(false /* allowRGBA1010102 */);
        if (format != HAL_PIXEL_FORMAT_YCBCR_P010) format = HAL_PIXEL_FORMAT_YV12;
    }
    if (format != mHalFormat) {
        C2StreamPixelFormatInfo::output pixelFormat(0u, format);
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        if (mIntf->config({&pixelFormat}, C2_MAY_BLOCK, &failures) == C2_OK)
            updates.push_back(C2Param::Copy(pixelFormat));
        mHalFormat = format;
    }

    if (mHalfOutput && updates.empty() && (mOutputCount++ & 1)) {
        /* decoded, not shown: the work ends without a picture */
        mPending.erase(index);
        finishIndex(index, work, nullptr, {});
        return true;
    }

    std::shared_ptr<C2GraphicBlock> block;
    C2MemoryUsage usage = {C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
    c2_status_t err = pool->fetchGraphicBlock((mWidth + 15) & ~15u, (mHeight + 1) & ~1u, format,
                                              usage, &block);
    if (err != C2_OK) {
        ALOGE("%s: fetchGraphicBlock %ux%u: %d", mInfo.name, mWidth, mHeight, err);
        return false;
    }
    {
        C2GraphicView view = block->map().get();
        if (view.error() != C2_OK || !copyFrame(f, view)) {
            ALOGE("%s: cannot write the output block", mInfo.name);
            return false;
        }
    }
    std::shared_ptr<C2Buffer> buffer = createGraphicBuffer(block, C2Rect(mWidth, mHeight));

    mPending.erase(index);
    finishIndex(index, work, buffer, std::move(updates));
    return true;
}

bool DecodeComponent::outputFrames(const std::shared_ptr<C2BlockPool>& pool,
                                   const std::unique_ptr<C2Work>& work) {
    while (true) {
        czvd_frame f;
        int r = czvd_receive(mDec, &f);
        if (r == -EAGAIN || r == -ENODATA) break;
        if (r < 0) {
            /* a broken picture: the stream goes on */
            ALOGW("%s: decoding error %d", mInfo.name, r);
            continue;
        }
        bool ok = outputFrame(pool, f, work);
        czvd_release(mDec, &f);
        if (!ok) return false;
    }

    /* the reorder depth the stream needs */
    const uint32_t delay = std::min<uint32_t>(czvd_delay(mDec) + 2, kMaxOutputDelay);
    if (delay > mOutputDelay) {
        C2PortActualDelayTuning::output tuning(delay);
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        if (mIntf->config({&tuning}, C2_MAY_BLOCK, &failures) == C2_OK && work) {
            work->worklets.front()->output.configUpdate.push_back(C2Param::Copy(tuning));
            mOutputDelay = delay;
        }
    }

    /* works the decoder will never answer (dropped / hidden pictures) */
    while (mPending.size() > mOutputDelay + kPendingSlack) {
        const uint64_t oldest = mPending.begin()->first;
        mPending.erase(mPending.begin());
        finishIndex(oldest, work, nullptr, {});
    }
    return true;
}

void DecodeComponent::drainDecoder(const std::shared_ptr<C2BlockPool>& pool,
                                   const std::unique_ptr<C2Work>& work) {
    czvd_send_eos(mDec);
    (void)outputFrames(pool, work);
    finishAllPending(work);
    /* takes input again (from a key frame) */
    czvd_flush(mDec);
}

void DecodeComponent::process(const std::unique_ptr<C2Work>& work,
                              const std::shared_ptr<C2BlockPool>& pool) {
    work->result = C2_OK;
    work->workletsProcessed = 0u;
    work->worklets.front()->output.configUpdate.clear();
    work->worklets.front()->output.flags = work->input.flags;
    if (mSignalledError || mSignalledOutputEos) {
        work->result = C2_BAD_VALUE;
        return;
    }
    if (!mOutputDelay) {
        IntfImpl::Lock lock = mIntf->lock();
        mOutputDelay = mIntf->getOutputDelay_l()->value;
    }

    const uint64_t index = work->input.ordinal.frameIndex.peeku();
    const bool eos = work->input.flags & C2FrameData::FLAG_END_OF_STREAM;
    const bool csd = work->input.flags & C2FrameData::FLAG_CODEC_CONFIG;
    size_t size = 0;
    C2ReadView view = mDummyReadView;
    if (!work->input.buffers.empty()) {
        view = work->input.buffers[0]->data().linearBlocks().front().map().get();
        size = view.capacity();
        if (size && view.error()) {
            ALOGE("%s: input map: %d", mInfo.name, view.error());
            work->result = C2_CORRUPTED;
            work->workletsProcessed = 1u;
            return;
        }
    }

    if (csd) {
        /* H.264 / HEVC parameter sets go in as packets; the others need none */
        if (size && (mInfo.codec == CZVD_H264 || mInfo.codec == CZVD_HEVC)) {
            int r;
            while ((r = czvd_send(mDec, view.data(), size, -1)) == -EAGAIN)
                if (!outputFrames(pool, work)) break;
            if (r < 0) ALOGW("%s: codec config: %d", mInfo.name, r);
        }
        fillEmptyWork(work);
        return;
    }

    if (size) {
        /* the stream's frame rate, over every 64 inputs */
        const uint64_t ts = work->input.ordinal.timestamp.peeku();
        if (!mRateCount || ts < mRateStartUs) {
            mRateStartUs = ts;
            mRateCount = 1;
        } else if (++mRateCount == 65) {
            const uint64_t span = ts - mRateStartUs;
            const bool half = span > 0 && 64 * 1000000ull / span > 130;
            if (half != mHalfOutput)
                ALOGI("%s: %llu frames a second: %s", mInfo.name,
                      (unsigned long long)(span ? 64 * 1000000ull / span : 0),
                      half ? "every other picture goes out" : "every picture goes out");
            mHalfOutput = half;
            mRateStartUs = ts;
            mRateCount = 1;
        }
        int r;
        while ((r = czvd_send(mDec, view.data(), size, (int64_t)index)) == -EAGAIN) {
            if (!outputFrames(pool, work)) {
                mSignalledError = true;
                work->result = C2_CORRUPTED;
                work->workletsProcessed = 1u;
                return;
            }
        }
        if (r < 0) {
            ALOGW("%s: frame %llu refused: %d", mInfo.name, (unsigned long long)index, r);
            size = 0;
        } else {
            mPending[index] = true;
            mInputSinceFlush = true;
        }
    }
    /* FFmpeg has its copy */
    work->input.buffers.clear();

    if (!outputFrames(pool, work)) {
        mSignalledError = true;
        work->result = C2_CORRUPTED;
        if (!work->workletsProcessed) fillEmptyWork(work);
        return;
    }

    if (eos) {
        drainDecoder(pool, work);
        mSignalledOutputEos = true;
        if (!work->workletsProcessed) fillEmptyWork(work);
        else work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
    } else if (!size && !work->workletsProcessed) {
        fillEmptyWork(work);
    }
}

c2_status_t DecodeComponent::drain(uint32_t drainMode, const std::shared_ptr<C2BlockPool>& pool) {
    if (drainMode == NO_DRAIN) return C2_OK;
    if (drainMode == DRAIN_CHAIN) return C2_OMITTED;
    drainDecoder(pool, nullptr);
    return C2_OK;
}

}  // namespace cezanne::codec2
