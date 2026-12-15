#define LOG_TAG "cezanne.camera.device"

#include "Device.h"

#include "VendorTags.h"

#include <aidl/android/hardware/camera/device/StreamConfigurationMode.h>
#include <aidl/android/hardware/camera/device/StreamRotation.h>
#include <aidl/android/hardware/camera/device/StreamType.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <system/camera_metadata.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <set>

#include "Provider.h"
#include "Session.h"

namespace cezanne::camera {

using ::aidl::android::hardware::camera::common::TorchModeStatus;
using ::aidl::android::hardware::camera::device::StreamConfigurationMode;
using ::aidl::android::hardware::camera::device::StreamRotation;
using ::aidl::android::hardware::camera::device::StreamType;
using ::aidl::android::hardware::graphics::common::PixelFormat;

namespace {

/*
 * Optics: main 64 MP f/1.89 (focal length 3466 px at 1.6 um from the Arch
 * port's stereo calibration), front 20 MP f/2.2, ultrawide 13 MP f/2.4
 * (119 deg), macro 5 MP f/2.2 at 50 mm equivalent (Xiaomi's "telemacro":
 * 4.2 mm on its 2.9 mm wide sensor; the main camera sees 2.16 times its
 * field with it focused close, where a 4 mm lens moves out by 0.5 mm. It
 * had 2.2 mm, the f-number, and twice the field), mono 2 MP "depth" (1124
 * px at 1.75 um).
 */
/*
 * Colour calibrations. The main sensor's is Xiaomi's, from a DNG of MIUI's
 * Pro mode (ColorMatrix1/2, ForwardMatrix1/2). The others have none to copy:
 * theirs come from the matrices and white points of the software ISP's
 * tuning files (/vendor/etc/libcamera/ipa/simple/<model>.yaml), with the
 * saturation folded into those taken out again: forward = sRGB to XYZ D50 x
 * CCM, colour = neutral x forward^-1 x (illuminant to D50). The front
 * sensor's tuning has one matrix for every light.
 */
const Calibration kImx682 = {
        {66679, -15889, -8574, -57394, 138979, 14302, -13788, 26515, 60362},
        {153146, -46960, -21506, -47623, 144533, 670, -7175, 23872, 23296},
        {67314, 19504, 9602, 27618, 81821, -9441, 2165, -23245, 103601},
        {57449, 18401, 20570, 19382, 74538, 6079, -1450, -52869, 136841}};
const Calibration kS5k3t2 = {
        {135295, -49561, -18895, -73421, 172510, -2503, 70396, -68721, 59755},
        {227339, -129556, -25307, -85788, 199468, -14695, 36475, -45697, 103881},
        {49916, 33837, 12669, 20698, 72115, 7188, -24204, 34478, 72247},
        {49916, 33837, 12669, 20698, 72115, 7188, -24204, 34478, 72247}};
const Calibration kHi1337 = {
        {99748, -32491, -15138, -42141, 127562, 11392, -934, 7944, 48636},
        {307658, -182282, -46486, -45124, 150168, -1471, -507, 8446, 48084},
        {54196, 30698, 11587, 18479, 88642, -7043, -1576, -9397, 93571},
        {45817, 29045, 21525, 11594, 81276, 7065, -4154, -37042, 123745}};
const Calibration kS5k5e9 = {
        {75109, -14400, -10220, -37208, 118594, 15415, 1172, 10970, 56349},
        {221130, -98798, -30500, -40150, 140399, 10428, 282, 10141, 54316},
        {68149, 18779, 9482, 22677, 91283, -13967, -4344, -12383, 99196},
        {57334, 18874, 20202, 13744, 84693, 1554, -8000, -42444, 133064}};

const ModelInfo kModels[] = {
        {"imx682", 0, 5.55f, 1.89f, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB, true, 1.6f,
         &kImx682, 3200, {2.32e-7, 1.10e-7, 9.7e-9}},
        {"s5k3t2", 1, 3.04f, 2.2f, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG, false, 1.6f,
         &kS5k3t2, 1600, {4.08e-7, 9.7e-8, 4.51e-8}},
        {"hi1337", 2, 1.73f, 2.4f, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG, false, 1.12f,
         &kHi1337, 1600, {1.75e-7, 0.0, 5.59e-8}},
        {"s5k5e9", 3, 4.2f, 2.2f, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG, false, 1.12f,
         &kS5k5e9, 1600, {3.74e-7, 1.87e-7, 1.20e-7}},
        {"ov02b1b", 4, 1.97f, 2.4f, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_MONO, false, 1.75f,
         nullptr, 1600, {5e-7, 0.0, 5e-8}},
};
const ModelInfo kUnknownModel = {"", 9, 4.0f, 2.0f,
                                 ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB, false, 1.6f,
                                 nullptr, 1600, {5e-7, 0.0, 5e-8}};

/*
 * The lens shading table of a sensor's tuning file: 15 x 15 cells of red,
 * green and blue gains (the corners up to 3.8), as a lens shading map (R,
 * G, G, B a cell). Ones without a table: the RAW frames are as the sensor
 * gave them either way.
 */
std::vector<float> loadShadingMap(const char* model) {
    const size_t cells = kShadingMapW * kShadingMapH;
    std::vector<float> map(4 * cells, 1.0f);
    std::ifstream in(std::string("/vendor/etc/libcamera/ipa/simple/") + model + ".yaml");
    std::string line;
    bool lens = false;
    while (std::getline(in, line)) {
        if (line.find("- Lens:") != std::string::npos) lens = true;
        size_t at = line.find("gains: [");
        if (!lens || at == std::string::npos) continue;
        std::vector<float> v;
        const char* p = line.c_str() + at + 8;
        char* end = nullptr;
        for (;;) {
            float f = strtof(p, &end);
            if (end == p) break;
            v.push_back(f);
            p = end;
            while (*p == ',' || *p == ' ') p++;
        }
        if (v.size() == 3 * cells)
            for (size_t i = 0; i < cells; i++) {
                map[4 * i] = v[3 * i];
                map[4 * i + 1] = map[4 * i + 2] = v[3 * i + 1];
                map[4 * i + 3] = v[3 * i + 2];
            }
        else
            ALOGW("%s: %zu shading gains, not %zu", model, v.size(), 3 * cells);
        break;
    }
    return map;
}

const std::pair<int, int> kCandidateSizes[] = {
        {4000, 3000}, {3840, 2160}, {3264, 2448}, {2592, 1944}, {2560, 1440}, {1920, 1440},
        {1920, 1080}, {1600, 1200}, {1440, 1080}, {1280, 960},  {1280, 720},  {1024, 768},
        /* square: the face enrolment page's preview (Settings, face_preview_width) */
        {1080, 1080}, {720, 720},
        {800, 600},   {720, 480},   {640, 480},   {640, 360},   {352, 288},   {320, 240},
        {176, 144},
};

const int32_t kThumbnailSizes[] = {0, 0, 160, 120, 320, 180, 320, 240};

/* request keys the HAL reads or echoes */
const int32_t kRequestKeys[] = {
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
        ANDROID_CONTROL_AE_LOCK,
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
        ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AF_TRIGGER,
        ANDROID_CONTROL_AWB_LOCK,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE,
        ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_EDGE_MODE,
        ANDROID_FLASH_MODE,
        ANDROID_HOT_PIXEL_MODE,
        ANDROID_JPEG_GPS_COORDINATES,
        ANDROID_JPEG_GPS_PROCESSING_METHOD,
        ANDROID_JPEG_GPS_TIMESTAMP,
        ANDROID_JPEG_ORIENTATION,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_JPEG_THUMBNAIL_SIZE,
        ANDROID_LENS_APERTURE,
        ANDROID_LENS_FILTER_DENSITY,
        ANDROID_LENS_FOCAL_LENGTH,
        ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_SCALER_CROP_REGION,
        ANDROID_SENSOR_TEST_PATTERN_MODE,
        ANDROID_SHADING_MODE,
        ANDROID_STATISTICS_FACE_DETECT_MODE,
        ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
};

const int32_t kResultOnlyKeys[] = {
        ANDROID_CONTROL_AE_STATE,
        ANDROID_CONTROL_AF_STATE,
        ANDROID_CONTROL_AWB_STATE,
        ANDROID_FLASH_STATE,
        ANDROID_LENS_STATE,
        ANDROID_REQUEST_PIPELINE_DEPTH,
        ANDROID_SENSOR_EXPOSURE_TIME,
        ANDROID_SENSOR_FRAME_DURATION,
        ANDROID_SENSOR_ROLLING_SHUTTER_SKEW,
        ANDROID_SENSOR_SENSITIVITY,
        ANDROID_SENSOR_TIMESTAMP,
        ANDROID_STATISTICS_FACE_RECTANGLES,
        ANDROID_STATISTICS_FACE_SCORES,
        ANDROID_STATISTICS_SCENE_FLICKER,
};

template <typename T>
void put(HalMetadata& m, uint32_t tag, std::initializer_list<T> v) {
    m.update(tag, std::data(v), v.size());
}

void putU8(HalMetadata& m, uint32_t tag, std::initializer_list<uint8_t> v) {
    m.update(tag, std::data(v), v.size());
}

}  // namespace

bool concurrentModels(const std::string& a, const std::string& b) {
    auto pair = [&](const char* x, const char* y) {
        return (a == x && b == y) || (a == y && b == x);
    };
    return pair("imx682", "ov02b1b") || pair("hi1337", "ov02b1b");
}

const ModelInfo& modelInfo(const std::string& model) {
    for (const ModelInfo& m : kModels)
        if (model == m.model) return m;
    return kUnknownModel;
}

Device::Device(Provider* provider, int engineIndex, const czcam_info& info, std::string id,
               std::string name)
    : mProvider(provider),
      mEngineIndex(engineIndex),
      mInfo(info),
      mModel(modelInfo(info.model)),
      mId(std::move(id)),
      mName(std::move(name)) {
    /* not probed: the LED permissions are set in "on boot", next to this start */
    mFlash = mModel.flash;
    if (rawCalibrated()) mShadingMap = loadShadingMap(mInfo.model);
    buildStatic();
}

void Device::buildStatic() {
    const int W = mInfo.max_size[0], H = mInfo.max_size[1];
    HalMetadata& m = mStatic;

    /* sizes: the full field and the usual ones that fit */
    mSizes.push_back({W, H});
    for (auto [w, h] : kCandidateSizes)
        if (w <= W && h <= H && !(w == W && h == H)) mSizes.push_back({w, h});

    std::vector<int32_t> configs, durations, stalls;
    const int32_t formats[] = {HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED,
                               HAL_PIXEL_FORMAT_YCbCr_420_888, HAL_PIXEL_FORMAT_BLOB};
    std::vector<int64_t> minDurations, stallDurations;
    for (int32_t f : formats) {
        for (auto [w, h] : mSizes) {
            configs.insert(configs.end(),
                           {f, w, h, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
            minDurations.insert(minDurations.end(),
                                {f, w, h,
                                 burstOnlyFits(w, h) ? kFastFrameDurationNs
                                 : !fastFits(w, h) ? kFrameDurationNs
                                 : fast3Fits(w, h) ? kFast3FrameDurationNs
                                 : hasFast2()    ? kFast2FrameDurationNs
                                                 : kFastFrameDurationNs});
            /* JPEG on the CPU: ~15 ns a pixel on top of the frame */
            int64_t stall = f == HAL_PIXEL_FORMAT_BLOB ? kFrameDurationNs + int64_t(w) * h * 15 : 0;
            stallDurations.insert(stallDurations.end(), {f, w, h, stall});
        }
    }
    /*
     * RAW (DNG): the sensor's own 10-bit Bayer frame in 16 bits, where the
     * engine has it and the colour calibration is known (rawCalibrated()).
     */
    if (rawCalibrated()) {
        const int32_t rw = mInfo.raw_size[0], rh = mInfo.raw_size[1];
        configs.insert(configs.end(), {HAL_PIXEL_FORMAT_RAW16, rw, rh,
                                       ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
        minDurations.insert(minDurations.end(), {HAL_PIXEL_FORMAT_RAW16, rw, rh, kFrameDurationNs});
        stallDurations.insert(stallDurations.end(),
                              {HAL_PIXEL_FORMAT_RAW16, rw, rh, kFrameDurationNs});
    }
    /*
     * The sensor's full-resolution mode as one more JPEG size, slower than
     * 20 fps: with BURST_CAPTURE declared, Camera2 lists it among the "high
     * resolution" sizes, which a client has to ask for (CameraX: prefer
     * resolution over capture rate; Aperture: capture mode "maximise
     * quality").
     */
    if (hasFull()) {
        const int32_t fw = mInfo.full_size[0], fh = mInfo.full_size[1];
        const int64_t slow = 128'000'000;
        configs.insert(configs.end(), {HAL_PIXEL_FORMAT_BLOB, fw, fh,
                                       ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
        minDurations.insert(minDurations.end(), {HAL_PIXEL_FORMAT_BLOB, fw, fh, slow});
        stallDurations.insert(stallDurations.end(),
                              {HAL_PIXEL_FORMAT_BLOB, fw, fh, slow + int64_t(fw) * fh * 15});
    }
    m.update(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configs.data(), configs.size());
    m.update(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, minDurations.data(),
             minDurations.size());
    m.update(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stallDurations.data(),
             stallDurations.size());
    put<float>(m, ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, {10.0f});
    putU8(m, ANDROID_SCALER_CROPPING_TYPE, {ANDROID_SCALER_CROPPING_TYPE_FREEFORM});

    /* JPEG: worst case ~1 byte a pixel at quality 100, plus EXIF / thumbnail */
    mJpegMaxSize = int64_t(W) * H + 256 * 1024;
    if (hasFull()) mJpegMaxSize = int64_t(mInfo.full_size[0]) * mInfo.full_size[1] + 256 * 1024;
    put<int32_t>(m, ANDROID_JPEG_MAX_SIZE, {static_cast<int32_t>(mJpegMaxSize)});
    m.update(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, kThumbnailSizes,
             std::size(kThumbnailSizes));

    /* sensor: the processed field is the active array */
    put<int32_t>(m, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, {0, 0, W, H});
    put<int32_t>(m, ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, {0, 0, W, H});
    /* the raw frame where there is one (4624 wide; the ISP's output is 4 narrower): a
     * DNG's picture has to be the pixel array */
    if (rawCalibrated())
        put<int32_t>(m, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
                     {mInfo.raw_size[0], mInfo.raw_size[1]});
    else
        put<int32_t>(m, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {W, H});
    if (rawCalibrated()) {
        const Calibration& cal = *mModel.calibration;
        static const int32_t kIdentity[9] = {100000, 0, 0, 0, 100000, 0, 0, 0, 100000};
        auto matrix = [&m](uint32_t tag, const int32_t* v) {
            camera_metadata_rational_t r[9];
            for (int i = 0; i < 9; i++) r[i] = {v[i], 100000};
            m.update(tag, r, 9);
        };
        put<int32_t>(m, ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST_RANGE, {100, 100});
        putU8(m, ANDROID_SENSOR_REFERENCE_ILLUMINANT1, {ANDROID_SENSOR_REFERENCE_ILLUMINANT1_D65});
        putU8(m, ANDROID_SENSOR_REFERENCE_ILLUMINANT2,
              {ANDROID_SENSOR_REFERENCE_ILLUMINANT1_STANDARD_A});
        matrix(ANDROID_SENSOR_COLOR_TRANSFORM1, cal.color1);
        matrix(ANDROID_SENSOR_COLOR_TRANSFORM2, cal.color2);
        matrix(ANDROID_SENSOR_FORWARD_MATRIX1, cal.forward1);
        matrix(ANDROID_SENSOR_FORWARD_MATRIX2, cal.forward2);
        matrix(ANDROID_SENSOR_CALIBRATION_TRANSFORM1, kIdentity);
        matrix(ANDROID_SENSOR_CALIBRATION_TRANSFORM2, kIdentity);
    }
    float cellW = mInfo.unit_cell_nm[0] ? mInfo.unit_cell_nm[0] / 1e6f : mModel.pixelUm / 1000;
    float cellH = mInfo.unit_cell_nm[1] ? mInfo.unit_cell_nm[1] / 1e6f : mModel.pixelUm / 1000;
    put<float>(m, ANDROID_SENSOR_INFO_PHYSICAL_SIZE, {W * cellW, H * cellH});
    put<int32_t>(m, ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, {kMinSensitivity, mModel.maxIso});
    put<int32_t>(m, ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, {mModel.maxIso});
    put<int64_t>(m, ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, {kMinExposureNs, maxExposureNs()});
    put<int64_t>(m, ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, {maxExposureNs()});
    putU8(m, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, {mModel.cfa});
    put<int32_t>(m, ANDROID_SENSOR_INFO_WHITE_LEVEL, {1023});
    put<int32_t>(m, ANDROID_SENSOR_BLACK_LEVEL_PATTERN, {64, 64, 64, 64});
    /* the results' times are on the sensor events' clock (Session::completeRequest) */
    putU8(m, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, {ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME});
    /* the RAW frames are the sensor's: the shading map of the results corrects them */
    putU8(m, ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED,
          {uint8_t(rawCalibrated() ? ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED_FALSE
                                   : ANDROID_SENSOR_INFO_LENS_SHADING_APPLIED_TRUE)});
    put<int32_t>(m, ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
                 {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});
    /* Android: clockwise turn to upright; libcamera's Rotation is the other way */
    put<int32_t>(m, ANDROID_SENSOR_ORIENTATION, {(360 - mInfo.rotation) % 360});

    /* lens */
    putU8(m, ANDROID_LENS_FACING, {mInfo.location == CZCAM_FRONT ? uint8_t(ANDROID_LENS_FACING_FRONT)
                                   : mInfo.location == CZCAM_BACK ? uint8_t(ANDROID_LENS_FACING_BACK)
                                   : uint8_t(ANDROID_LENS_FACING_EXTERNAL)});
    put<float>(m, ANDROID_LENS_INFO_AVAILABLE_APERTURES, {mModel.aperture});
    put<float>(m, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, {mModel.focalLength});
    put<float>(m, ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, {0.0f});
    putU8(m, ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
          {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    if (mInfo.has_af) {
        put<float>(m, ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, {mInfo.lens_max_dioptres});
        put<float>(m, ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, {0.3f});
    } else {
        put<float>(m, ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, {0.0f});
        put<float>(m, ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, {0.0f});
    }
    putU8(m, ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
          {ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED});

    /* 3A: automatic white balance; automatic exposure with compensation or
     * manual exposure time / sensitivity (AE off: bracketing), autofocus
     * where there is a VCM; no locks */
    putU8(m, ANDROID_CONTROL_AVAILABLE_MODES, {ANDROID_CONTROL_MODE_AUTO});
    {
        std::vector<uint8_t> aeModes;
        if (mInfo.has_exposure) aeModes.push_back(ANDROID_CONTROL_AE_MODE_OFF);
        aeModes.push_back(ANDROID_CONTROL_AE_MODE_ON);
        if (mFlash) {
            /* stills with the LED: Session::controlsFor */
            aeModes.push_back(ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH);
            aeModes.push_back(ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH);
        }
        m.update(ANDROID_CONTROL_AE_AVAILABLE_MODES, aeModes.data(), aeModes.size());
    }
    if (hasFast()) {
        /*
         * 60 fps is another sensor mode: the range is a session key, so a
         * request that changes it makes the camera service configure the
         * streams again (Session::configureStreams picks the mode).
         */
        if (hasFast3())
            put<int32_t>(m, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                         {15, 30, 30, 30, kFastFps, kFastFps, kFast2Fps, kFast2Fps, kFast3Fps,
                          kFast3Fps});
        else if (hasFast2())
            put<int32_t>(m, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                         {15, 30, 30, 30, kFastFps, kFastFps, kFast2Fps, kFast2Fps});
        else
            put<int32_t>(m, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                         {15, 30, 30, 30, kFastFps, kFastFps});
        if (hasTele())
            put<int32_t>(m, ANDROID_REQUEST_AVAILABLE_SESSION_KEYS,
                         {ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
                          static_cast<int32_t>(kTagIspZoom2)});
        else
            put<int32_t>(m, ANDROID_REQUEST_AVAILABLE_SESSION_KEYS,
                         {ANDROID_CONTROL_AE_TARGET_FPS_RANGE});
    } else {
        put<int32_t>(m, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, {15, 30, 30, 30});
    }
    const int32_t evSteps = mInfo.has_exposure ? kEvSteps : 0;
    put<int32_t>(m, ANDROID_CONTROL_AE_COMPENSATION_RANGE, {-evSteps, evSteps});
    const camera_metadata_rational_t step = {1, 3};
    m.update(ANDROID_CONTROL_AE_COMPENSATION_STEP, &step, 1);
    putU8(m, ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
          {ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF, ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    putU8(m, ANDROID_CONTROL_AE_LOCK_AVAILABLE,
          {uint8_t(mInfo.has_lock ? ANDROID_CONTROL_AE_LOCK_AVAILABLE_TRUE
                                  : ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE)});
    putU8(m, ANDROID_CONTROL_AWB_AVAILABLE_MODES, {ANDROID_CONTROL_AWB_MODE_AUTO});
    putU8(m, ANDROID_CONTROL_AWB_LOCK_AVAILABLE,
          {uint8_t(mInfo.has_lock ? ANDROID_CONTROL_AWB_LOCK_AVAILABLE_TRUE
                                  : ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE)});
    if (mInfo.has_af)
        putU8(m, ANDROID_CONTROL_AF_AVAILABLE_MODES,
              {ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_MODE_AUTO,
               ANDROID_CONTROL_AF_MODE_MACRO, ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO,
               ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE});
    else
        putU8(m, ANDROID_CONTROL_AF_AVAILABLE_MODES, {ANDROID_CONTROL_AF_MODE_OFF});
    put<int32_t>(m, ANDROID_CONTROL_MAX_REGIONS, {0, 0, mInfo.has_af ? 1 : 0});
    putU8(m, ANDROID_CONTROL_AVAILABLE_EFFECTS, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    putU8(m, ANDROID_CONTROL_AVAILABLE_SCENE_MODES, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    /* electronic stabilisation (Eis: the gyroscope moves the crop window) */
    putU8(m, ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
          {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF,
           ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_ON});

    /* processing we do not do: OFF, and FAST (= OFF) as all devices list it */
    putU8(m, ANDROID_EDGE_AVAILABLE_EDGE_MODES, {ANDROID_EDGE_MODE_OFF, ANDROID_EDGE_MODE_FAST});
    putU8(m, ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
          {ANDROID_NOISE_REDUCTION_MODE_OFF, ANDROID_NOISE_REDUCTION_MODE_FAST});
    putU8(m, ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES,
          {ANDROID_HOT_PIXEL_MODE_OFF, ANDROID_HOT_PIXEL_MODE_FAST});
    putU8(m, ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
          {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF,
           ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST});
    putU8(m, ANDROID_SHADING_AVAILABLE_MODES, {ANDROID_SHADING_MODE_OFF, ANDROID_SHADING_MODE_FAST});
    /* rectangles and scores (Faces.h) */
    putU8(m, ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
          {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF, ANDROID_STATISTICS_FACE_DETECT_MODE_SIMPLE});
    put<int32_t>(m, ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, {Faces::kMaxFaces});
    putU8(m, ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
          {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    if (rawCalibrated()) {
        /* the tuning file's table (Session::complete) */
        putU8(m, ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
              {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF,
               ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_ON});
        put<int32_t>(m, ANDROID_LENS_INFO_SHADING_MAP_SIZE, {kShadingMapW, kShadingMapH});
    } else {
        putU8(m, ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
              {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    }

    /* flash: torch, and held on for still captures (Session::controlsFor) */
    putU8(m, ANDROID_FLASH_INFO_AVAILABLE, {mFlash ? uint8_t(ANDROID_FLASH_INFO_AVAILABLE_TRUE)
                                                   : uint8_t(ANDROID_FLASH_INFO_AVAILABLE_FALSE)});
    if (mFlash) {
        put<int32_t>(m, ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, {kTorchMaxLevel});
        put<int32_t>(m, ANDROID_FLASH_INFO_STRENGTH_DEFAULT_LEVEL, {kTorchDefaultLevel});
    }

    /* requests */
    putU8(m, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, {ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED});
    if (mInfo.mono)
        putU8(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
              {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
               ANDROID_REQUEST_AVAILABLE_CAPABILITIES_MONOCHROME});
    else if (rawCalibrated() && hasFull() && hasHighSpeed())
        putU8(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
              {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
               ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW,
               ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE,
               ANDROID_REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO});
    else if (rawCalibrated() && hasFull())
        putU8(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
              {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
               ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW,
               ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE});
    else if (rawCalibrated())
        putU8(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
              {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
               ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW});
    else
        putU8(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
              {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});
    if (hasHighSpeed()) {
        /* width, height, fps min, fps max, batch size: preview at 30 or at the full rate */
        std::vector<int32_t> hs;
        for (const auto& size : kHighSpeedSizes)
            for (int32_t fps : {kFast2Fps, kFast3Fps}) {
                if (fps > size.maxFps) continue;
                hs.insert(hs.end(), {size.width, size.height, 30, fps, fps / 30});
                hs.insert(hs.end(), {size.width, size.height, fps, fps, fps / 30});
            }
        m.update(ANDROID_CONTROL_AVAILABLE_HIGH_SPEED_VIDEO_CONFIGURATIONS, hs.data(), hs.size());
    }
    put<int32_t>(m, ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 3, 1});
    put<int32_t>(m, ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, {0});
    putU8(m, ANDROID_REQUEST_PIPELINE_MAX_DEPTH, {kMaxInflight + 2});
    put<int32_t>(m, ANDROID_REQUEST_PARTIAL_RESULT_COUNT, {1});
    put<int32_t>(m, ANDROID_SYNC_MAX_LATENCY, {ANDROID_SYNC_MAX_LATENCY_UNKNOWN});

    std::vector<int32_t> requestKeys(std::begin(kRequestKeys), std::end(kRequestKeys));
    if (mInfo.has_af) {
        requestKeys.push_back(ANDROID_CONTROL_AF_REGIONS);
        requestKeys.push_back(ANDROID_LENS_FOCUS_DISTANCE);
    }
    if (mInfo.has_exposure) {
        requestKeys.push_back(ANDROID_SENSOR_EXPOSURE_TIME);
        requestKeys.push_back(ANDROID_SENSOR_SENSITIVITY);
    }
    if (hasBurst()) requestKeys.push_back(static_cast<int32_t>(kTagBurstMode));
    /* the look (style, local tone, noise reduction, sharpening): every camera */
    for (uint32_t tag = kTagIspStyle; tag < kTagIspEnd; tag++)
        if (tag != kTagIspZoom2 || hasTele()) requestKeys.push_back(static_cast<int32_t>(tag));
    std::vector<int32_t> resultKeys = requestKeys;
    if (hasBurst()) {
        resultKeys.push_back(static_cast<int32_t>(kTagBurstState));
        resultKeys.push_back(static_cast<int32_t>(kTagBurstFrames));
        resultKeys.push_back(static_cast<int32_t>(kTagBurstCapacityMs));
    }
    for (int32_t k : kResultOnlyKeys)
        if (std::find(resultKeys.begin(), resultKeys.end(), k) == resultKeys.end())
            resultKeys.push_back(k);
    if (!mInfo.has_af) resultKeys.push_back(ANDROID_LENS_FOCUS_DISTANCE);
    if (rawCalibrated()) {
        resultKeys.push_back(ANDROID_SENSOR_NEUTRAL_COLOR_POINT);
        resultKeys.push_back(ANDROID_SENSOR_NOISE_PROFILE);
        resultKeys.push_back(ANDROID_SENSOR_GREEN_SPLIT);
        resultKeys.push_back(ANDROID_COLOR_CORRECTION_GAINS);
        resultKeys.push_back(ANDROID_COLOR_CORRECTION_TRANSFORM);
        resultKeys.push_back(ANDROID_STATISTICS_LENS_SHADING_MAP);
        resultKeys.push_back(ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST);
    }
    m.update(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys.data(), requestKeys.size());
    m.update(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys.data(), resultKeys.size());

    /* last: every key above */
    std::vector<int32_t> keys;
    const camera_metadata_t* raw = m.getAndLock();
    for (size_t i = 0; i < get_camera_metadata_entry_count(raw); i++) {
        camera_metadata_ro_entry e;
        if (!get_camera_metadata_ro_entry(raw, i, &e)) keys.push_back(e.tag);
    }
    m.unlock(raw);
    keys.push_back(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS);
    m.update(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, keys.data(), keys.size());
    m.sort();
}

Status Device::defaultSettings(RequestTemplate type, HalMetadata* out) const {
    uint8_t intent, afMode;
    int32_t fps[2] = {15, 30};
    const bool af = mInfo.has_af;
    switch (type) {
        case RequestTemplate::PREVIEW:
            intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
            afMode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
            break;
        case RequestTemplate::STILL_CAPTURE:
            intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
            afMode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
            break;
        case RequestTemplate::VIDEO_RECORD:
            intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
            afMode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
            fps[0] = 30;
            break;
        case RequestTemplate::VIDEO_SNAPSHOT:
            intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
            afMode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
            fps[0] = 30;
            break;
        default:
            /* MANUAL / ZERO_SHUTTER_LAG need capabilities we do not have */
            return Status::ILLEGAL_ARGUMENT;
    }
    if (!af) afMode = ANDROID_CONTROL_AF_MODE_OFF;

    HalMetadata& m = *out;
    putU8(m, ANDROID_CONTROL_CAPTURE_INTENT, {intent});
    putU8(m, ANDROID_CONTROL_MODE, {ANDROID_CONTROL_MODE_AUTO});
    putU8(m, ANDROID_CONTROL_AE_MODE, {ANDROID_CONTROL_AE_MODE_ON});
    putU8(m, ANDROID_CONTROL_AE_LOCK, {ANDROID_CONTROL_AE_LOCK_OFF});
    put<int32_t>(m, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    m.update(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, fps, 2);
    putU8(m, ANDROID_CONTROL_AE_ANTIBANDING_MODE, {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    putU8(m, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, {ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE});
    putU8(m, ANDROID_CONTROL_AF_MODE, {afMode});
    putU8(m, ANDROID_CONTROL_AF_TRIGGER, {ANDROID_CONTROL_AF_TRIGGER_IDLE});
    putU8(m, ANDROID_CONTROL_AWB_MODE, {ANDROID_CONTROL_AWB_MODE_AUTO});
    putU8(m, ANDROID_CONTROL_AWB_LOCK, {ANDROID_CONTROL_AWB_LOCK_OFF});
    putU8(m, ANDROID_CONTROL_EFFECT_MODE, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    putU8(m, ANDROID_CONTROL_SCENE_MODE, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    putU8(m, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
          {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    if (af) {
        put<int32_t>(m, ANDROID_CONTROL_AF_REGIONS, {0, 0, 0, 0, 0});
        /* no LENS_FOCUS_DISTANCE: AF off without one holds the lens (Session) */
    }
    putU8(m, ANDROID_FLASH_MODE, {ANDROID_FLASH_MODE_OFF});
    putU8(m, ANDROID_JPEG_QUALITY, {95});
    putU8(m, ANDROID_JPEG_THUMBNAIL_QUALITY, {85});
    put<int32_t>(m, ANDROID_JPEG_THUMBNAIL_SIZE, {320, 240});
    put<int32_t>(m, ANDROID_JPEG_ORIENTATION, {0});
    put<float>(m, ANDROID_LENS_APERTURE, {mModel.aperture});
    put<float>(m, ANDROID_LENS_FOCAL_LENGTH, {mModel.focalLength});
    put<float>(m, ANDROID_LENS_FILTER_DENSITY, {0.0f});
    putU8(m, ANDROID_LENS_OPTICAL_STABILIZATION_MODE, {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    put<int32_t>(m, ANDROID_SCALER_CROP_REGION, {0, 0, mInfo.max_size[0], mInfo.max_size[1]});
    put<int32_t>(m, ANDROID_SENSOR_TEST_PATTERN_MODE, {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});
    putU8(m, ANDROID_STATISTICS_FACE_DETECT_MODE, {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    putU8(m, ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE, {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    putU8(m, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
          {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    putU8(m, ANDROID_NOISE_REDUCTION_MODE, {ANDROID_NOISE_REDUCTION_MODE_FAST});
    putU8(m, ANDROID_EDGE_MODE, {ANDROID_EDGE_MODE_FAST});
    putU8(m, ANDROID_HOT_PIXEL_MODE, {ANDROID_HOT_PIXEL_MODE_FAST});
    putU8(m, ANDROID_SHADING_MODE, {ANDROID_SHADING_MODE_FAST});
    putU8(m, ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
          {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST});
    return Status::OK;
}

Status Device::validate(const StreamConfiguration& cfg) const {
    if (cfg.operationMode == StreamConfigurationMode::CONSTRAINED_HIGH_SPEED_MODE) {
        /* one or two streams (preview, recorder) of one of the high-speed sizes */
        if (!hasHighSpeed() || cfg.streams.empty() || cfg.streams.size() > 2)
            return Status::ILLEGAL_ARGUMENT;
        for (const auto& s : cfg.streams) {
            bool known = false;
            for (const auto& size : kHighSpeedSizes)
                known |= s.width == size.width && s.height == size.height;
            if (!known || s.streamType != StreamType::OUTPUT ||
                s.format != PixelFormat::IMPLEMENTATION_DEFINED ||
                s.width != cfg.streams[0].width || s.height != cfg.streams[0].height)
                return Status::ILLEGAL_ARGUMENT;
        }
        return Status::OK;
    }
    if (cfg.operationMode != StreamConfigurationMode::NORMAL_MODE) return Status::ILLEGAL_ARGUMENT;
    int processed = 0, blobs = 0, raws = 0;
    for (const auto& s : cfg.streams) {
        if (s.streamType != StreamType::OUTPUT || s.rotation != StreamRotation::ROTATION_0 ||
            !s.physicalCameraId.empty())
            return Status::ILLEGAL_ARGUMENT;
        const bool fullBlob = s.format == PixelFormat::BLOB && hasFull() &&
                              s.width == mInfo.full_size[0] && s.height == mInfo.full_size[1];
        if (s.format != PixelFormat::RAW16 && !fullBlob &&
            (s.width <= 0 || s.height <= 0 || s.width > mInfo.max_size[0] ||
             s.height > mInfo.max_size[1]))
            return Status::ILLEGAL_ARGUMENT;
        switch (s.format) {
            case PixelFormat::BLOB:
                blobs++;
                break;
            case PixelFormat::RAW16:
                if (!rawCalibrated() || s.width != mInfo.raw_size[0] ||
                    s.height != mInfo.raw_size[1])
                    return Status::ILLEGAL_ARGUMENT;
                raws++;
                break;
            case PixelFormat::IMPLEMENTATION_DEFINED:
            case PixelFormat::YCBCR_420_888:
            case PixelFormat::RGBA_8888:
            case PixelFormat::RGBX_8888:
                processed++;
                break;
            default:
                return Status::ILLEGAL_ARGUMENT;
        }
    }
    if (cfg.streams.empty() || processed > 3 || blobs > 1 || raws > 1)
        return Status::ILLEGAL_ARGUMENT;
    return Status::OK;
}

ndk::ScopedAStatus Device::getCameraCharacteristics(AidlMetadata* out) {
    const camera_metadata_t* raw = mStatic.getAndLock();
    toAidl(raw, out);
    mStatic.unlock(raw);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Device::getPhysicalCameraCharacteristics(const std::string&, AidlMetadata*) {
    return fromStatus(Status::ILLEGAL_ARGUMENT);
}

ndk::ScopedAStatus Device::getResourceCost(CameraResourceCost* out) {
    /* the colour cameras share one CAMSV engine; the mono one has its own:
     * conflicts list who cannot run together, two at most */
    out->resourceCost = 50;
    out->conflictingDevices = mConflicts;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Device::isStreamCombinationSupported(const StreamConfiguration& streams,
                                                        bool* out) {
    *out = validate(streams) == Status::OK;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Device::open(const std::shared_ptr<ICameraDeviceCallback>& callback,
                                std::shared_ptr<ICameraDeviceSession>* out) {
    std::lock_guard<std::mutex> l(mLock);
    if (auto s = mSession.lock(); s && !s->closed()) return fromStatus(Status::CAMERA_IN_USE);
    if (!callback) return fromStatus(Status::ILLEGAL_ARGUMENT);

    if (mFlash && Torch::get().level()) {
        Torch::get().set(0);
    }
    auto session = ndk::SharedRefBase::make<Session>(this, callback);
    Status st = session->initialize();
    if (st != Status::OK) return fromStatus(st);
    mSession = session;
    if (mFlash) mProvider->torchStatus(mName, TorchModeStatus::NOT_AVAILABLE);
    *out = session;
    return ndk::ScopedAStatus::ok();
}

void Device::sessionClosed(Session*) {
    if (mFlash) {
        Torch::get().set(0);
        mProvider->torchStatus(mName, TorchModeStatus::AVAILABLE_OFF);
    }
}

ndk::ScopedAStatus Device::openInjectionSession(const std::shared_ptr<ICameraDeviceCallback>&,
                                                std::shared_ptr<ICameraInjectionSession>*) {
    return fromStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus Device::setTorchMode(bool on) {
    if (!mFlash) return fromStatus(Status::OPERATION_NOT_SUPPORTED);
    std::lock_guard<std::mutex> l(mLock);
    if (auto s = mSession.lock(); s && !s->closed()) return fromStatus(Status::CAMERA_IN_USE);
    if (!Torch::get().set(on ? mTorchLevel : 0)) return fromStatus(Status::INTERNAL_ERROR);
    mProvider->torchStatus(mName, on ? TorchModeStatus::AVAILABLE_ON : TorchModeStatus::AVAILABLE_OFF);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Device::turnOnTorchWithStrengthLevel(int32_t level) {
    if (!mFlash) return fromStatus(Status::OPERATION_NOT_SUPPORTED);
    if (level < 1 || level > kTorchMaxLevel) return fromStatus(Status::ILLEGAL_ARGUMENT);
    std::lock_guard<std::mutex> l(mLock);
    if (auto s = mSession.lock(); s && !s->closed()) return fromStatus(Status::CAMERA_IN_USE);
    mTorchLevel = level;
    if (!Torch::get().set(level)) return fromStatus(Status::INTERNAL_ERROR);
    mProvider->torchStatus(mName, TorchModeStatus::AVAILABLE_ON);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Device::getTorchStrengthLevel(int32_t* out) {
    if (!mFlash) return fromStatus(Status::OPERATION_NOT_SUPPORTED);
    *out = mTorchLevel;
    return ndk::ScopedAStatus::ok();
}

}  // namespace cezanne::camera
