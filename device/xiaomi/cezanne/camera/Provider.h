#pragma once

#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <aidl/android/hardware/camera/provider/ICameraProviderCallback.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Common.h"

namespace cezanne::camera {

class Device;

using ::aidl::android::hardware::camera::common::TorchModeStatus;
using ::aidl::android::hardware::camera::common::VendorTagSection;
using ::aidl::android::hardware::camera::device::ICameraDevice;
using ::aidl::android::hardware::camera::provider::BnCameraProvider;
using ::aidl::android::hardware::camera::provider::CameraIdAndStreamCombination;
using ::aidl::android::hardware::camera::provider::ConcurrentCameraIdCombination;
using ::aidl::android::hardware::camera::provider::ICameraProviderCallback;

class Provider : public BnCameraProvider {
  public:
    /* enumerates the engine's cameras */
    bool initialize();

    ndk::ScopedAStatus setCallback(const std::shared_ptr<ICameraProviderCallback>& cb) override;
    ndk::ScopedAStatus getVendorTags(std::vector<VendorTagSection>* out) override;
    ndk::ScopedAStatus getCameraIdList(std::vector<std::string>* out) override;
    ndk::ScopedAStatus getCameraDeviceInterface(const std::string& name,
                                                std::shared_ptr<ICameraDevice>* out) override;
    ndk::ScopedAStatus notifyDeviceStateChange(int64_t state) override;
    ndk::ScopedAStatus getConcurrentCameraIds(
            std::vector<ConcurrentCameraIdCombination>* out) override;
    ndk::ScopedAStatus isConcurrentStreamCombinationSupported(
            const std::vector<CameraIdAndStreamCombination>& configs, bool* out) override;

    void torchStatus(const std::string& name, TorchModeStatus status);

  private:
    std::mutex mLock;
    std::shared_ptr<ICameraProviderCallback> mCallback;
    std::vector<std::string> mNames;
    std::map<std::string, std::shared_ptr<Device>> mDevices;
    std::vector<std::vector<std::string>> mConcurrent;  /* camera ids */
};

}  // namespace cezanne::camera
