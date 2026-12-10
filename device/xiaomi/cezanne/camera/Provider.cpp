#define LOG_TAG "cezanne.camera.provider"

#include "Provider.h"

#include "VendorTags.h"

#include <czcam.h>

#include <algorithm>

#include "Device.h"

namespace cezanne::camera {

bool Provider::initialize() {
    int n = czcam_init();
    if (n < 0) {
        ALOGE("camera engine: %d", n);
        return false;
    }
    /* Android ids in a fixed order: main, front, ultrawide, macro */
    std::vector<std::pair<czcam_info, int>> cams;
    for (int i = 0; i < n; i++) {
        czcam_info info;
        if (czcam_get_info(i, &info) == 0) cams.push_back({info, i});
    }
    std::stable_sort(cams.begin(), cams.end(), [](const auto& a, const auto& b) {
        return modelInfo(a.first.model).order < modelInfo(b.first.model).order;
    });
    for (size_t id = 0; id < cams.size(); id++) {
        const auto& [info, index] = cams[id];
        std::string name = "device@1.1/internal/" + std::to_string(id);
        auto dev = ndk::SharedRefBase::make<Device>(this, index, info, std::to_string(id), name);
        ALOGI("%s: %s (%s), %dx%d, rotation %d, %s", name.c_str(), info.model, info.id,
              info.max_size[0], info.max_size[1], info.rotation, info.has_af ? "AF" : "fixed focus");
        mNames.push_back(name);
        mDevices[name] = dev;
    }
    for (auto& [name, dev] : mDevices) {
        std::vector<std::string> conflicts;
        for (const auto& o : mNames)
            if (o != name && !concurrentModels(dev->info().model, mDevices[o]->info().model))
                conflicts.push_back(o);
        dev->setConflicts(conflicts);
    }
    for (size_t a = 0; a < mNames.size(); a++)
        for (size_t b = a + 1; b < mNames.size(); b++)
            if (concurrentModels(mDevices[mNames[a]]->info().model,
                                 mDevices[mNames[b]]->info().model))
                mConcurrent.push_back({std::to_string(a), std::to_string(b)});
    return true;
}

ndk::ScopedAStatus Provider::setCallback(const std::shared_ptr<ICameraProviderCallback>& cb) {
    std::lock_guard<std::mutex> l(mLock);
    mCallback = cb;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Provider::getVendorTags(std::vector<VendorTagSection>* out) {
    using ::aidl::android::hardware::camera::common::CameraMetadataType;
    using ::aidl::android::hardware::camera::common::VendorTag;
    out->clear();
    VendorTagSection section;
    section.sectionName = kBurstSection;
    const char* names[] = {"mode", "state", "frames", "capacityMs"};
    for (uint32_t tag = kTagBurstMode; tag < kTagBurstEnd; tag++) {
        VendorTag t;
        t.tagId = static_cast<int32_t>(tag);
        t.tagName = names[tag - kTagBurstMode];
        t.tagType = CameraMetadataType::INT32;
        section.tags.push_back(std::move(t));
    }
    out->push_back(std::move(section));
    VendorTagSection look;
    look.sectionName = kIspSection;
    const char* lookNames[] = {"style", "tone", "denoise", "sharpen", "zoom2"};
    for (uint32_t tag = kTagIspStyle; tag < kTagIspEnd; tag++) {
        VendorTag t;
        t.tagId = static_cast<int32_t>(tag);
        t.tagName = lookNames[tag - kTagIspStyle];
        t.tagType = CameraMetadataType::INT32;
        look.tags.push_back(std::move(t));
    }
    out->push_back(std::move(look));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Provider::getCameraIdList(std::vector<std::string>* out) {
    *out = mNames;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Provider::getCameraDeviceInterface(const std::string& name,
                                                      std::shared_ptr<ICameraDevice>* out) {
    auto it = mDevices.find(name);
    if (it == mDevices.end()) return fromStatus(Status::ILLEGAL_ARGUMENT);
    *out = it->second;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Provider::notifyDeviceStateChange(int64_t) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Provider::getConcurrentCameraIds(
        std::vector<ConcurrentCameraIdCombination>* out) {
    out->clear();
    for (const auto& ids : mConcurrent) {
        ConcurrentCameraIdCombination c;
        c.combination = ids;
        out->push_back(c);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Provider::isConcurrentStreamCombinationSupported(
        const std::vector<CameraIdAndStreamCombination>& configs, bool* out) {
    *out = false;
    std::vector<std::string> ids;
    for (const auto& c : configs) {
        auto it = mDevices.find("device@1.1/internal/" + c.cameraId);
        if (it == mDevices.end()) return ndk::ScopedAStatus::ok();
        if (it->second->validate(c.streamConfiguration) != Status::OK)
            return ndk::ScopedAStatus::ok();
        ids.push_back(c.cameraId);
    }
    if (ids.size() == 1) {
        *out = true;
    } else if (ids.size() == 2) {
        for (const auto& pair : mConcurrent)
            if ((pair[0] == ids[0] && pair[1] == ids[1]) || (pair[0] == ids[1] && pair[1] == ids[0]))
                *out = true;
    }
    return ndk::ScopedAStatus::ok();
}

void Provider::torchStatus(const std::string& name, TorchModeStatus status) {
    std::shared_ptr<ICameraProviderCallback> cb;
    {
        std::lock_guard<std::mutex> l(mLock);
        cb = mCallback;
    }
    if (cb) cb->torchModeStatusChange(name, status);
}

}  // namespace cezanne::camera
