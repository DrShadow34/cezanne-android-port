#pragma once

#include <aidl/android/hardware/camera/device/BnCameraDevice.h>
#include <aidl/android/hardware/camera/device/RequestTemplate.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>

#include <czcam.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Common.h"
#include "Torch.h"

namespace cezanne::camera {

class Provider;
class Session;

using ::aidl::android::hardware::camera::common::CameraResourceCost;
using ::aidl::android::hardware::camera::device::BnCameraDevice;
using ::aidl::android::hardware::camera::device::ICameraDeviceCallback;
using ::aidl::android::hardware::camera::device::ICameraDeviceSession;
using ::aidl::android::hardware::camera::device::ICameraInjectionSession;
using ::aidl::android::hardware::camera::device::RequestTemplate;
using ::aidl::android::hardware::camera::device::StreamConfiguration;

class Device : public BnCameraDevice {
  public:
    Device(Provider* provider, int engineIndex, const czcam_info& info, std::string id,
           std::string name);

    ndk::ScopedAStatus getCameraCharacteristics(AidlMetadata* out) override;
    ndk::ScopedAStatus getPhysicalCameraCharacteristics(const std::string& id,
                                                        AidlMetadata* out) override;
    ndk::ScopedAStatus getResourceCost(CameraResourceCost* out) override;
    ndk::ScopedAStatus isStreamCombinationSupported(const StreamConfiguration& streams,
                                                    bool* out) override;
    ndk::ScopedAStatus open(const std::shared_ptr<ICameraDeviceCallback>& callback,
                            std::shared_ptr<ICameraDeviceSession>* out) override;
    ndk::ScopedAStatus openInjectionSession(const std::shared_ptr<ICameraDeviceCallback>& cb,
                                            std::shared_ptr<ICameraInjectionSession>* out) override;
    ndk::ScopedAStatus setTorchMode(bool on) override;
    ndk::ScopedAStatus turnOnTorchWithStrengthLevel(int32_t level) override;
    ndk::ScopedAStatus getTorchStrengthLevel(int32_t* out) override;

    /* for the session */
    const czcam_info& info() const { return mInfo; }
    const ModelInfo& model() const { return mModel; }
    /* the sensor's larger mode (the IMX682's 64 MP at 7.8 fps), offered as one JPEG size:
     * a session with it runs the whole pipeline in that mode */
    bool hasFull() const { return mInfo.full_size[0] > mInfo.max_size[0]; }
    bool hasTele() const { return mInfo.tele_size[0] > 0; }
    /* its faster mode on the field's middle rows (4624x2600 at 60 fps): sessions that ask
     * for 60 fps with streams up to 1080p run in it */
    bool hasFast() const {
        return mInfo.fast_size[0] > 0 && mInfo.fast_size[1] > 0 &&
               mInfo.fast_size[1] < mInfo.max_size[1];
    }
    bool hasFast2() const { return hasFast() && mInfo.fast2_size[0] >= kFastMaxWidth &&
                                   mInfo.fast2_size[1] >= kFastMaxHeight; }
    /*
     * The 240 fps mode (fast3). What arrives depends on the encoder: H.264 at
     * 720p takes all 240 (camtest FPS=240 VSIZE=1280x720: 239 fps), at 1080p
     * 120, HEVC there about 170: a recording at 1080p has all 240 only as a
     * raw burst (Session::burstControl, the app's "True fps").
     */
    static constexpr bool kOfferFast3 = true;
    bool hasFast3() const { return kOfferFast3 && hasFast2() && mInfo.fast3_size[0] > 0; }
    /* the sensor mode for a session's highest frame rate: 0 default, 1 fast, 2 fast2,
     * 3 fast3 */
    int fastLevel(int fps) const {
        return fps > kFast2Fps && hasFast3() ? 3
               : fps > kFastFps && hasFast2() ? 2
               : fps > 30 && hasFast()        ? 1
                                              : 0;
    }
    /*
     * Constrained high-speed sessions (CameraConstrainedHighSpeedCaptureSession): what
     * 240 fps needs, the camera service handing over its requests in batches of 8.
     * 120 fps is offered there too.
     */
    bool hasHighSpeed() const { return hasFast2() && mInfo.fast3_size[0] > 0; }
    /* the sensor mode of such a session by its highest frame rate (none given: 240) */
    int highSpeedLevel(int fps) const {
        return !hasHighSpeed() ? 0 : fps <= 0 || fps > kFast2Fps ? 3 : fps > kFastFps ? 2 : 1;
    }
    bool fast3Fits(int w, int h) const { return hasFast3() && fastFits(w, h); }
    /* raw bursts (Session::burstControl): the main camera's sensor modes through the
     * engine's store */
    bool hasBurst() const { return hasFast(); }
    bool fastFits(int w, int h) const {
        return hasFast() && w <= kFastMaxWidth && h <= kFastMaxHeight;
    }
    /* 60 fps as a raw burst only (see kBurstMaxWidth) */
    bool burstOnlyFits(int w, int h) const {
        return hasBurst() && !fastFits(w, h) && w <= kBurstMaxWidth && h <= kBurstMaxHeight;
    }
    /* the main sensor takes exposures longer than its frame (stills only) */
    int64_t maxExposureNs() const { return hasFull() ? kLongExposureNs : kFrameDurationNs; }
    /* RAW16 stream + DNG metadata: a raw frame covering the active array from the
     * engine and a sensor whose colour calibration is in Device.cpp */
    bool rawCalibrated() const {
        return !mInfo.mono && mInfo.raw_size[0] >= mInfo.max_size[0] &&
               mInfo.raw_size[1] >= mInfo.max_size[1] && mModel.calibration;
    }
    /* android.statistics.lensShadingMap for the RAW frames */
    const std::vector<float>& shadingMap() const { return mShadingMap; }
    int engineIndex() const { return mEngineIndex; }
    const HalMetadata& staticInfo() const { return mStatic; }
    bool hasFlash() const { return mFlash; }
    const std::string& name() const { return mName; }
    /* the processed output sizes we advertise */
    const std::vector<std::pair<int, int>>& sizes() const { return mSizes; }
    int64_t jpegMaxSize() const { return mJpegMaxSize; }
    Status validate(const StreamConfiguration& cfg) const;
    Status defaultSettings(RequestTemplate type, HalMetadata* out) const;
    void sessionClosed(Session* s);
    void setConflicts(std::vector<std::string> names) { mConflicts = std::move(names); }

  private:
    void buildStatic();

    Provider* mProvider;
    int mEngineIndex;
    czcam_info mInfo;
    const ModelInfo& mModel;
    std::vector<float> mShadingMap;
    std::string mId, mName;
    bool mFlash;
    HalMetadata mStatic;
    std::vector<std::pair<int, int>> mSizes;
    int64_t mJpegMaxSize = 0;
    std::vector<std::string> mConflicts;

    std::mutex mLock;
    std::weak_ptr<Session> mSession;
    int mTorchLevel = kTorchDefaultLevel;
};

}  // namespace cezanne::camera
