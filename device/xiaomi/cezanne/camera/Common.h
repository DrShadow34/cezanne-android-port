/*
 * Camera HAL for the Redmi K30 Ultra (cezanne): AIDL camera provider V1 on
 * the czcam engine (libcamera simple pipeline + software ISP, NDK build).
 * Shared definitions.
 */
#pragma once

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <android/binder_auto_utils.h>
#include <log/log.h>

#include <CameraMetadata.h>

#include <cstdint>
#include <utility>
#include <string>
#include <vector>

namespace cezanne::camera {

using ::aidl::android::hardware::camera::common::Status;
using HalMetadata = ::android::hardware::camera::common::helper::CameraMetadata;

/* android.lens.info.shadingMapSize of the cameras with calibrated RAW: the
 * grid of the tuning files' Lens tables */
constexpr int kShadingMapW = 15, kShadingMapH = 15;

using AidlMetadata = ::aidl::android::hardware::camera::device::CameraMetadata;

inline ndk::ScopedAStatus fromStatus(Status s) {
    if (s == Status::OK) return ndk::ScopedAStatus::ok();
    return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(s));
}

/* camera_metadata_t blob <-> AIDL CameraMetadata (a copy of the raw blob) */
void toAidl(const camera_metadata_t* m, AidlMetadata* out);
/* false if the blob is not a valid camera_metadata_t; empty stays empty */
bool fromAidl(const AidlMetadata& in, HalMetadata* out);

/* per sensor model: what the kernel / libcamera do not tell */
/*
 * A sensor's colour calibration as a DNG has it, rationals / 100000: XYZ to
 * the sensor's colours under D65 (1) and Standard A (2), and the white
 * balanced sensor colours to XYZ D50.
 */
struct Calibration {
    int32_t color1[9], color2[9], forward1[9], forward2[9];
};

struct ModelInfo {
    const char* model;
    int order;              /* Android camera id order */
    float focalLength;      /* mm */
    float aperture;         /* f-number */
    uint8_t cfa;            /* ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_* */
    bool flash;             /* the MT6360 LEDs sit next to it */
    float pixelUm;          /* if libcamera has no UnitCellSize */
    const Calibration* calibration;     /* nullptr: none, no RAW stream */
    int32_t maxIso;         /* 100 x the largest analogue gain the sensor takes */
    /*
     * Read noise by analogue gain g, as the variance of a raw sample over
     * the range white - black squared (SENSOR_NOISE_PROFILE's O):
     * noise[0] + noise[1] g + noise[2] g^2. Measured in the dark (camtest
     * RAWTEST, 2026-11-20).
     */
    double noise[3];
};
const ModelInfo& modelInfo(const std::string& model);

/* sensors that can stream at the same time (separate CAMSV engines and
 * links): the mono "depth" camera next to the main or the ultrawide one */
bool concurrentModels(const std::string& a, const std::string& b);

constexpr int64_t kFrameDurationNs = 33333333;  /* the sensors run at 30 fps */
/* the IMX682's faster mode (the middle 2600 rows): 60 fps, for streams up to 1080p
 * (and the 4:3 sizes of that width: CameraX pairs a 1600x1200 preview with 1080p video) */
constexpr int64_t kFastFrameDurationNs = 16666667;
constexpr int32_t kFastFps = 60;
/* and its 2312x1736 mode (the whole field): 120 fps, the same stream sizes */
constexpr int64_t kFast2FrameDurationNs = 8333333;
constexpr int32_t kFast2Fps = 120;
/* and its 1920x1080 mode (the middle 3840x2160 of the binned frame): 240 fps */
constexpr int64_t kFast3FrameDurationNs = 4166667;
constexpr int32_t kFast3Fps = 240;
constexpr int kFastMaxWidth = 1920, kFastMaxHeight = 1440;
/*
 * Above that, up to 4K, the 60 fps mode is for raw bursts only: neither the
 * ISP nor an encoder follows it there, so the stream shows every second
 * frame (30 a second) and a burst (Session::burstControl) has all 60.
 */
constexpr int kBurstMaxWidth = 3840, kBurstMaxHeight = 2160;
/* constrained high-speed sessions: their stream sizes, and a HAL stream's buffers there
 * (requests come in batches of fps / 30, up to 8) */
/* {width, height, highest frame rate}: at 1080p the H.264 encoder stops at 120 fps (the
 * HEVC one near 170); 720p it takes at 240 */
struct HighSpeedSize {
    int width, height, maxFps;
};
constexpr HighSpeedSize kHighSpeedSizes[] = {{1920, 1080, 120}, {1280, 720, 240}};
constexpr int kHighSpeedMaxBuffers = 24;
constexpr int kEngineBuffers = 4;               /* ISP output buffers */
constexpr int kMaxInflight = 6;                 /* per HAL stream */
constexpr int64_t kMinExposureNs = 100000;      /* manual exposure (AE off) */
constexpr int64_t kLongExposureNs = 30000000000;/* its longest where the sensor stretches the frame */
constexpr int32_t kMinSensitivity = 100;        /* ISO 100 = analogue gain 1 */
constexpr int32_t kEvSteps = 6;                 /* AE compensation +-2 EV in 1/3 steps */

}  // namespace cezanne::camera
