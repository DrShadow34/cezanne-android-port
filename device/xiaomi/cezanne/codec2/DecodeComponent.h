/*
 * Codec2 video decoders of the Redmi K30 Ultra on cezanne-vdec (czvd:
 * FFmpeg + VA-API), one class for H.264, HEVC, VP8, VP9 and AV1.
 */
#pragma once

#include <SimpleC2Component.h>
#include <SimpleC2Interface.h>

#include <czvd.h>

#include <map>
#include <vector>
#include <memory>

namespace cezanne::codec2 {

using ::android::SimpleC2Component;

struct CodecInfo {
    const char* name;           /* c2.cezanne.*.decoder */
    const char* mediaType;
    int codec;                  /* enum czvd_codec */
};

/* the decoders, in the order they are listed */
const std::vector<CodecInfo>& decoders();

class DecodeComponent : public SimpleC2Component {
  public:
    class IntfImpl;

    DecodeComponent(const CodecInfo& info, c2_node_id_t id,
                    const std::shared_ptr<IntfImpl>& intfImpl);
    ~DecodeComponent() override;

    static std::shared_ptr<IntfImpl> makeIntf(const CodecInfo& info,
                                              const std::shared_ptr<C2ReflectorHelper>& helper);
    static std::shared_ptr<C2ComponentInterface> makeInterface(
            const CodecInfo& info, c2_node_id_t id,
            const std::shared_ptr<C2ReflectorHelper>& helper);

    // SimpleC2Component
    c2_status_t onInit() override;
    c2_status_t onStop() override;
    void onReset() override;
    void onRelease() override;
    c2_status_t onFlush_sm() override;
    void process(const std::unique_ptr<C2Work>& work,
                 const std::shared_ptr<C2BlockPool>& pool) override;
    c2_status_t drain(uint32_t drainMode, const std::shared_ptr<C2BlockPool>& pool) override;

  private:
    /* frames that are ready, into output works; false on a fatal error */
    bool outputFrames(const std::shared_ptr<C2BlockPool>& pool,
                      const std::unique_ptr<C2Work>& work);
    bool outputFrame(const std::shared_ptr<C2BlockPool>& pool, const czvd_frame& f,
                     const std::unique_ptr<C2Work>& work);
    /* completes the work of `index`: the current one or a pending one */
    void finishIndex(uint64_t index, const std::unique_ptr<C2Work>& work,
                     std::shared_ptr<C2Buffer> buffer,
                     std::vector<std::unique_ptr<C2Param>> updates);
    void finishAllPending(const std::unique_ptr<C2Work>& work);
    void drainDecoder(const std::shared_ptr<C2BlockPool>& pool,
                      const std::unique_ptr<C2Work>& work);
    void resetState();

    const CodecInfo mInfo;
    std::shared_ptr<IntfImpl> mIntf;
    czvd* mDec = nullptr;

    /* works whose input went in and whose frame has not come out, by index */
    std::map<uint64_t, bool> mPending;
    uint32_t mWidth = 0, mHeight = 0;
    uint32_t mHalFormat = 0;
    uint32_t mOutputDelay = 0;
    int mColour[4] = {-1, -1, -1, -1};
    bool mSignalledError = false;
    bool mSignalledOutputEos = false;
    bool mInputSinceFlush = false;
    /*
     * A stream faster than the hardware and the copy into the output block
     * manage together (above ~130 frames a second: 240 fps recordings):
     * every picture is decoded, every other one goes out. A player that
     * gets them all late skips to the next key frame again and again
     * (about 9 pictures a second on the screen).
     */
    uint64_t mRateStartUs = 0;
    uint32_t mRateCount = 0;
    bool mHalfOutput = false;
    uint32_t mOutputCount = 0;
};

}  // namespace cezanne::codec2
