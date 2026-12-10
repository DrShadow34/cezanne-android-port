#include "Sensors.h"

#include <android-base/logging.h>
#include <fcntl.h>
#include <hardware_legacy/power.h>
#include <poll.h>
#include <sys/mman.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/hardware_buffer.h>
#include <vndk/hardware_buffer.h>
#include <sched.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <utils/SystemClock.h>

#include <algorithm>
#include <cstring>
#include <ctime>

namespace aidl::android::hardware::sensors {

using ndk::ScopedAStatus;
using EventPayload = Event::EventPayload;
using MetaDataEventType = EventPayload::MetaData::MetaDataEventType;

static constexpr const char* kHubDevice = "/dev/hf_manager";
static constexpr const char* kWakeLockName = "SensorsHAL_WAKEUP";
static constexpr const char* kDozeWakeLockName = "SensorsHAL_doze_light";

// hf_manager / Android sensor types
static constexpr uint8_t kHubAccel = 1, kHubMag = 2, kHubGyro = 4, kHubLight = 5, kHubProx = 8,
                         kHubSigMotion = 17, kHubStepDetector = 18, kHubStepCounter = 19,
                         kHubTilt = 22, kHubPickup = 25;

// Motion: a private wake-up one-shot sensor for the phone moved (nudged,
// slid, turned, tilted) while SystemUI's always-on display sleeps; it shows
// the AOD again. The hub's own detectors, any of them: wake gesture (23,
// the one that answered a user's nudges), glance (24), device orientation
// (27), motion detect (30) and flat (60). Alone each keeps the 26 MHz
// nearly off; together they ask for it as often as the pick-up gesture
// does (50/s, 6-7 %), and next to it (on in doze anyway) cost nothing
// more. Reports in the first second after the enable are the hub's
// current state, not a movement: dropped. Value: the hub type that fired.
static constexpr uint8_t kHubMotion = 0xfd;
static constexpr uint8_t kMotionHubTypes[] = {23, 24, 27, 30, 60};
static constexpr int64_t kMotionQuietNs = 1000000000LL;
static constexpr SensorType kMotion =
        static_cast<SensorType>(static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 3);
static constexpr const char* kMotionType = "org.cezanne.sensor.motion";

static constexpr uint32_t kOnChange =
        static_cast<uint32_t>(SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE);
static constexpr int64_t kPickupQuietNs = 1500000000LL;
static constexpr uint32_t kOneShot =
        static_cast<uint32_t>(SensorInfo::SENSOR_FLAG_BITS_ONE_SHOT_MODE);
static constexpr uint32_t kSpecial =
        static_cast<uint32_t>(SensorInfo::SENSOR_FLAG_BITS_SPECIAL_REPORTING_MODE);
static constexpr uint32_t kModeMask =
        static_cast<uint32_t>(SensorInfo::SENSOR_FLAG_BITS_MASK_REPORTING_MODE);
static constexpr uint32_t kWakeUp = static_cast<uint32_t>(SensorInfo::SENSOR_FLAG_BITS_WAKE_UP);

// hub period for sensors without a rate (special, one-shot), as scp_iio's
static constexpr int64_t kEventPeriodNs = 200000000;

// Doze brightness: SystemUI's doze_brightness_sensor_type, a bin of the
// ambient light (0 dark, 1 bright) that config_doze_brightness_sensor_to_
// brightness maps to the AOD's brightness (and drm_hwcomposer that to the
// panel's dim or bright doze). Bright above 50 lux (the Arch AOD's switch),
// dark again below 35.
static constexpr SensorType kDozeBrightness = SensorType::DEVICE_PRIVATE_BASE;
static constexpr const char* kDozeBrightnessType = "org.cezanne.sensor.doze_brightness";
static constexpr float kDozeBrightLux = 50.0f, kDozeDarkLux = 35.0f;

// UDFPS long press: SystemUI's config_dozeUdfpsLongPressSensorType, a wake-up
// one-shot sensor for a finger on the fingerprint spot while the device
// dozes (always-on display, system suspended). Not the hub's: the touch
// controller, kept in its gesture mode through suspend while the sensor is
// on (the driver's fod_wake), reports the press in fod_press ("count x y
// overlap", pollable). Values as SystemUI reads them: x, y, -, major, minor.
static constexpr uint8_t kNoHub = 0xff;
static constexpr SensorType kUdfpsLongPress =
        static_cast<SensorType>(static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 1);
static constexpr const char* kUdfpsLongPressType = "org.cezanne.sensor.udfps_long_press";
static constexpr const char* kFodWake = "/sys/bus/i2c/devices/0-005d/fod_wake";
static constexpr const char* kFodPress = "/sys/bus/i2c/devices/0-005d/fod_press";

// Single tap: SystemUI's config_dozeTapSensorType, a wake-up one-shot sensor
// for a tap anywhere while the system is suspended (the touch controller's
// gesture mode, driver sysfs single_tap_wake; taps counted in single_tap,
// pollable). It brings a sleeping always-on display back (SystemUI). No
// coordinates: values -1.
static constexpr uint8_t kTouchTap = 0xfe;
static constexpr SensorType kSingleTap =
        static_cast<SensorType>(static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 2);
static constexpr const char* kSingleTapType = "org.cezanne.sensor.single_tap";
static constexpr const char* kTapWake = "/sys/bus/i2c/devices/0-005d/single_tap_wake";
static constexpr const char* kTapCount = "/sys/bus/i2c/devices/0-005d/single_tap";

// The hub's units (/proc/hf_manager gains): accelerometer m/s^2 * 1000,
// gyroscope rad/s * 1e6 and magnetic field uT * 100 (calibrated; the bias in
// word 3..5), light lux, proximity 0 near / 1 far, step count, 1 per step /
// significant motion. Axes are Android's already. The ranges are the parts'
// (the hub firmware picks the full scale; not readable here).
// Direct channels (sensor events written straight into memory the client
// shares, no event queue: head tracking, a camera application's gyroscope
// samples): accelerometer and gyroscope, in ashmem or a gralloc buffer, up
// to RateLevel FAST (200 Hz, the hub's fastest).
static constexpr uint32_t kDirectFast = (2u << 7) | 0x400 | 0x800;
static constexpr size_t kDirectEventSize = 104;     // sensors_event_t

// Batching in the hub's FIFO (accelerometer, gyroscope, field): it delivers
// a batched sensor in bursts of ~300 events (3 s at 100 Hz, hubflush
// 2026-11-26) when the latency allows, and answers a FLUSH with the data it
// held, then a flush event (action 1). Without it every sample of GMS's 10
// ms accelerometer (5 s latency allowed) woke the AP: ~15 mA screen on.
static constexpr int32_t kHubFifoEvents = 300;
static constexpr uint8_t kHubFlushAction = 1;
// a flush the hub never answers is completed after this
static constexpr int64_t kFlushTimeoutNs = 1000000000;

static SensorInfo makeInfo(const char* name, const char* vendor, SensorType type, float maxRange,
                       float resolution, float power, int32_t minDelayUs, int32_t maxDelayUs,
                       uint32_t flags) {
    SensorInfo i;
    i.name = name;
    i.vendor = vendor;
    i.version = 1;
    i.type = type;
    i.typeAsString = "";
    i.maxRange = maxRange;
    i.resolution = resolution;
    i.power = power;
    i.minDelayUs = minDelayUs;
    i.maxDelayUs = maxDelayUs;
    i.fifoReservedEventCount = 0;
    i.fifoMaxEventCount = 0;
    i.requiredPermission = "";
    i.flags = flags;
    return i;
}

Sensors::Sensors() {
    std::vector<HubSensor> list;
    auto add = [&list](uint8_t hubType, SensorInfo i) {
        i.sensorHandle = static_cast<int32_t>(list.size() + 1);
        if ((hubType == kHubAccel || hubType == kHubGyro || hubType == kHubMag) &&
            (i.flags & kModeMask) == 0 /* continuous */)
            i.fifoMaxEventCount = kHubFifoEvents;
        int64_t period = i.maxDelayUs > 0 ? i.maxDelayUs * 1000LL : kEventPeriodNs;
        list.push_back({hubType, i, false, period, false, 0});
    };
    // ICM-40607: +-16 g, +-2000 dps; AK09918: 4912 uT, 0.15 uT/LSB
    add(kHubAccel, makeInfo("ICM-40607 Accelerometer", "TDK InvenSense", SensorType::ACCELEROMETER,
                        156.9064f, 0.001f, 0.25f, 5000, 200000, kDirectFast));
    add(kHubGyro, makeInfo("ICM-40607 Gyroscope", "TDK InvenSense", SensorType::GYROSCOPE,
                       34.906586f, 0.000001f, 0.6f, 5000, 200000, kDirectFast));
    add(kHubMag, makeInfo("AK09918 Magnetometer", "AKM", SensorType::MAGNETIC_FIELD, 4912.0f, 0.15f,
                      1.1f, 10000, 200000, 0));
    add(kHubLight, makeInfo("BU27030 Ambient Light", "ROHM", SensorType::LIGHT, 65535.0f, 1.0f,
                        0.1f, 0, 1000000, kOnChange));
    add(kHubProx, makeInfo("TMD2755 Proximity", "ams", SensorType::PROXIMITY, 5.0f, 5.0f, 0.1f, 0,
                       1000000, kOnChange | kWakeUp));
    // handles 1..5 above stay as they were; the same parts, field / rate
    // plus the hub's bias
    add(kHubMag, makeInfo("AK09918 Magnetometer Uncalibrated", "AKM",
                          SensorType::MAGNETIC_FIELD_UNCALIBRATED, 4912.0f, 0.15f, 1.1f, 10000,
                          200000, 0));
    add(kHubGyro, makeInfo("ICM-40607 Gyroscope Uncalibrated", "TDK InvenSense",
                           SensorType::GYROSCOPE_UNCALIBRATED, 34.906586f, 0.000001f, 0.6f, 5000,
                           200000, kDirectFast));
    // the hub's own algorithms on the accelerometer
    add(kHubStepDetector, makeInfo("Step Detector", "MediaTek", SensorType::STEP_DETECTOR, 1.0f,
                                   1.0f, 0.05f, 0, 0, kSpecial));
    add(kHubStepCounter, makeInfo("Step Counter", "MediaTek", SensorType::STEP_COUNTER,
                                  4294967295.0f, 1.0f, 0.05f, 0, 1000000, kOnChange));
    add(kHubSigMotion, makeInfo("Significant Motion", "MediaTek", SensorType::SIGNIFICANT_MOTION,
                                1.0f, 1.0f, 0.05f, -1, 0, kOneShot | kWakeUp));
    // on the light sensor (handle 11)
    {
        SensorInfo i = makeInfo("Doze Brightness", "cezanne", kDozeBrightness, 1.0f, 1.0f, 0.1f,
                                0, 1000000, kOnChange);
        i.typeAsString = kDozeBrightnessType;
        add(kHubLight, i);
    }
    // on the touch controller (handle 12)
    {
        SensorInfo i = makeInfo("UDFPS Long Press", "cezanne", kUdfpsLongPress, 2400.0f, 1.0f,
                                0.1f, -1, 0, kOneShot | kWakeUp);
        i.typeAsString = kUdfpsLongPressType;
        add(kNoHub, i);
    }
    // the hub's gestures, after the fixed handles above (13, 14): lifting the
    // phone (Xiaomi's algorithm; SystemUI's "lift to check phone" on the
    // ambient display) and tilt
    add(kHubPickup, makeInfo("Pick Up Gesture", "Xiaomi", SensorType::PICK_UP_GESTURE, 1.0f, 1.0f,
                             0.05f, -1, 0, kOneShot | kWakeUp));
    add(kHubTilt, makeInfo("Tilt Detector", "MediaTek", SensorType::TILT_DETECTOR, 1.0f, 1.0f,
                           0.05f, 0, 0, kSpecial | kWakeUp));
    // the touch controller again (handle 15)
    {
        SensorInfo i = makeInfo("Single Tap", "cezanne", kSingleTap, 1.0f, 1.0f, 0.1f, -1, 0,
                                kOneShot | kWakeUp);
        i.typeAsString = kSingleTapType;
        add(kTouchTap, i);
    }
    // the hub's motion detectors together (handle 16)
    {
        SensorInfo i = makeInfo("Motion", "cezanne", kMotion, 255.0f, 1.0f, 0.05f, -1, 0,
                                kOneShot | kWakeUp);
        i.typeAsString = kMotionType;
        add(kHubMotion, i);
    }
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        mSensors = std::move(list);
    }

    mReadThread = std::thread([this] { readLoop(); });
    mFodThread = std::thread([this] { fodLoop(); });
    mTapThread = std::thread([this] { tapLoop(); });
    mDozeThread = std::thread([this] { dozeLoop(); });
}

Sensors::~Sensors() {
    mStop = true;
    mReadThread.join();
    mFodThread.join();
    mTapThread.join();
    mDozeThread.join();
    mReadWakeLockQueueRun = false;
    if (mWakeLockThread.joinable()) mWakeLockThread.join();
    {
        std::lock_guard<std::mutex> lock(mWriteLock);
        if (mEventQueueFlag) EventFlag::deleteEventFlag(&mEventQueueFlag);
    }
    if (mHubFd >= 0) close(mHubFd);
}

Sensors::HubSensor* Sensors::find(int32_t handle) {
    if (handle < 1 || handle > static_cast<int32_t>(mSensors.size())) return nullptr;
    return &mSensors[handle - 1];
}

bool Sensors::hubCommand(uint8_t type, uint8_t action, int64_t delayNs, int64_t latencyNs) {
    struct hf_manager_cmd cmd = {};
    cmd.sensor_type = type;
    cmd.action = action;
    cmd.delay = delayNs;
    cmd.latency = latencyNs;
    int fd = mHubFd;
    if (fd < 0) {
        LOG(ERROR) << kHubDevice << " not open, type " << int(type) << " action " << int(action);
        return false;
    }
    // hf_manager's write() returns 0 once the hub took the command
    if (write(fd, &cmd, sizeof(cmd)) < 0) {
        PLOG(ERROR) << "hub type " << int(type) << " action " << int(action);
        return false;
    }
    return true;
}

// The hub sensor on at the fastest period its enabled Android sensors want,
// or off without one
void Sensors::updateHub(uint8_t hubType) {
    if (hubType == kNoHub || hubType == kTouchTap) {
        bool on = false;
        for (const auto& c : mSensors) on |= c.hubType == hubType && c.enabled;
        const char* path = hubType == kNoHub ? kFodWake : kTapWake;
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd < 0 || write(fd, on ? "1" : "0", 1) != 1) PLOG(ERROR) << path;
        if (fd >= 0) close(fd);
        return;
    }
    if (hubType == kHubMotion) {
        bool on = false;
        for (const auto& c : mSensors) on |= c.hubType == kHubMotion && c.enabled;
        for (uint8_t t : kMotionHubTypes) {
            bool was = mHubPeriod.count(t) != 0;
            if (on && !was) {
                hubCommand(t, HF_MANAGER_SENSOR_ENABLE, kEventPeriodNs);
                mHubPeriod[t] = kEventPeriodNs;
            } else if (!on && was) {
                hubCommand(t, HF_MANAGER_SENSOR_DISABLE, 0);
                mHubPeriod.erase(t);
            }
        }
        return;
    }
    // the fastest period and the shortest latency of its users (none while a
    // direct channel reads it: those need every sample at once)
    int64_t period = -1, latency = -1;
    for (const auto& c : mSensors) {
        if (c.hubType != hubType) continue;
        if (c.info.type == kDozeBrightness && !(mDozeWindow && mDozeLight)) continue;
        if (c.enabled && (period < 0 || c.periodNs < period)) period = c.periodNs;
        if (c.enabled && (latency < 0 || c.latencyNs < latency)) latency = c.latencyNs;
        if (c.directPeriodNs > 0 && (period < 0 || c.directPeriodNs < period))
            period = c.directPeriodNs;
        if (c.directPeriodNs > 0) latency = 0;
    }
    if (latency < 0) latency = 0;
    // the proximity sensor while the always-on display is up: in the light's
    // windows only (dozeLoop)
    if (hubType == kHubProx && mDoze && !mDozeWindow) period = -1;
    auto on = mHubPeriod.find(hubType);
    if (period < 0) {
        if (on != mHubPeriod.end()) {
            hubCommand(hubType, HF_MANAGER_SENSOR_DISABLE, 0);
            mHubPeriod.erase(on);
            mHubLatency.erase(hubType);
        }
    } else if (on == mHubPeriod.end() || on->second != period ||
               mHubLatency[hubType] != latency) {
        hubCommand(hubType, HF_MANAGER_SENSOR_ENABLE, period, latency);
        mHubPeriod[hubType] = period;
        mHubLatency[hubType] = latency;
    }
}

ScopedAStatus Sensors::activate(int32_t sensorHandle, bool enabled) {
    std::vector<Event> first;
    bool wakeup = false;
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        HubSensor* s = find(sensorHandle);
        if (!s) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        // on-change sensors: the first event after enabling always goes out
        if (enabled) s->haveLast = false;
        if (enabled && !s->enabled) s->enabledAt = ::android::elapsedRealtimeNano();
        if (enabled && !s->enabled) s->upright = false;
        if (enabled && s->info.type == kDozeBrightness) mDozeKick = true;
        // a proximity sensor going on in the always-on display: its first
        // value from a window now
        if (enabled && !s->enabled && s->hubType == kHubProx && mDoze) mDozeKick = true;
        bool hubWasOn = mHubPeriod.count(s->hubType) != 0;
        s->enabled = enabled;
        if (s->info.type == kDozeBrightness) {
            mDoze = enabled;
            updateHub(kHubProx);
        }
        updateHub(s->hubType);
        // The hub reports light / proximity changes only: a sensor joining a
        // hub sensor that is on already (the doze brightness next to the
        // light sensor) gets its first event from the last sample.
        auto last = mHubLast.find(s->hubType);
        Event out;
        if (enabled && hubWasOn && (s->info.flags & kModeMask) == kOnChange &&
            last != mHubLast.end() && makeEvent(last->second, s, &out)) {
            out.timestamp = ::android::elapsedRealtimeNano();
            first.push_back(out);
            wakeup = s->info.flags & kWakeUp;
        }
    }
    if (!first.empty()) postEvents(first, wakeup);
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::batch(int32_t sensorHandle, int64_t samplingPeriodNs,
                             int64_t maxReportLatencyNs) {
    std::lock_guard<std::mutex> lock(mStateLock);
    HubSensor* s = find(sensorHandle);
    if (!s) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    uint32_t mode = s->info.flags & kModeMask;
    // no rate for special and one-shot sensors (kEventPeriodNs for the hub)
    if (mode == kSpecial || mode == kOneShot) return ScopedAStatus::ok();
    samplingPeriodNs = std::clamp<int64_t>(samplingPeriodNs, s->info.minDelayUs * 1000LL,
                                           s->info.maxDelayUs * 1000LL);
    int64_t latency = s->info.fifoMaxEventCount > 0 ? std::max<int64_t>(0, maxReportLatencyNs) : 0;
    if (s->periodNs != samplingPeriodNs || s->latencyNs != latency) {
        s->periodNs = samplingPeriodNs;
        s->latencyNs = latency;
        if (s->enabled) updateHub(s->hubType);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::flush(int32_t sensorHandle) {
    bool wakeup;
    {
        std::lock_guard<std::mutex> lock(mStateLock);
        HubSensor* s = find(sensorHandle);
        if (!s) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        if (!s->enabled || (s->info.flags & kModeMask) == kOneShot) {
            return ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(BnSensors::ERROR_BAD_VALUE));
        }
        wakeup = s->info.flags & kWakeUp;
        // batched in the hub: its flush event comes after the data it held
        auto l = mHubLatency.find(s->hubType);
        if (s->info.fifoMaxEventCount > 0 && l != mHubLatency.end() && l->second > 0 &&
            hubCommand(s->hubType, HF_MANAGER_SENSOR_FLUSH, 0)) {
            mFlushes[s->hubType].push_back({sensorHandle, ::android::elapsedRealtimeNano()});
            return ScopedAStatus::ok();
        }
    }
    // not batched: every earlier event is out already
    postEvents({flushComplete(sensorHandle)}, wakeup);
    return ScopedAStatus::ok();
}

Event Sensors::flushComplete(int32_t sensorHandle) {
    Event ev;
    ev.sensorHandle = sensorHandle;
    ev.sensorType = SensorType::META_DATA;
    ev.timestamp = 0;
    EventPayload::MetaData meta = {.what = MetaDataEventType::META_DATA_FLUSH_COMPLETE};
    ev.payload.set<EventPayload::Tag::meta>(meta);
    return ev;
}

// flushes the hub left unanswered (the sensor went off meanwhile, a lost
// event): completed late rather than never
void Sensors::expireFlushes(std::vector<Event>* events, std::vector<Event>* wakeEvents) {
    std::lock_guard<std::mutex> lock(mStateLock);
    const int64_t now = ::android::elapsedRealtimeNano();
    for (auto& [type, q] : mFlushes) {
        while (!q.empty() && now - q.front().at > kFlushTimeoutNs) {
            HubSensor* s = find(q.front().handle);
            LOG(WARNING) << "hub type " << int(type) << ": no flush event, completed";
            ((s && (s->info.flags & kWakeUp)) ? wakeEvents : events)
                    ->push_back(flushComplete(q.front().handle));
            q.pop_front();
        }
    }
}

ScopedAStatus Sensors::getSensorsList(std::vector<SensorInfo>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mStateLock);
    for (const auto& s : mSensors) _aidl_return->push_back(s.info);
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::initialize(
        const MQDescriptor<Event, SynchronizedReadWrite>& eventQueueDescriptor,
        const MQDescriptor<int32_t, SynchronizedReadWrite>& wakeLockDescriptor,
        const std::shared_ptr<ISensorsCallback>& sensorsCallback) {
    LOG(INFO) << "initializing";
    ScopedAStatus result = ScopedAStatus::ok();

    {
        std::lock_guard<std::mutex> lock(mStateLock);
        for (auto& s : mSensors) s.enabled = false;
        for (const auto& [type, period] : mHubPeriod)
            hubCommand(type, HF_MANAGER_SENSOR_DISABLE, 0);
        mHubPeriod.clear();
        mHubLatency.clear();
        mFlushes.clear();
    }

    if (mReadWakeLockQueueRun) {
        mReadWakeLockQueueRun = false;
        mWakeLockThread.join();
    }

    mCallback = sensorsCallback;
    {
        std::lock_guard<std::mutex> lock(mWriteLock);
        mEventQueue = std::make_unique<AidlMessageQueue<Event, SynchronizedReadWrite>>(
                eventQueueDescriptor, true /* resetPointers */);
        if (mEventQueueFlag) EventFlag::deleteEventFlag(&mEventQueueFlag);
        if (EventFlag::createEventFlag(mEventQueue->getEventFlagWord(), &mEventQueueFlag) !=
            ::android::OK) {
            result = ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        mWakeLockQueue = std::make_unique<AidlMessageQueue<int32_t, SynchronizedReadWrite>>(
                wakeLockDescriptor, true /* resetPointers */);
        if (!mCallback || !mEventQueue || !mWakeLockQueue || !mEventQueueFlag) {
            result = ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
    }

    mReadWakeLockQueueRun = true;
    mWakeLockThread = std::thread([this] { readWakeLockQueue(); });
    return result;
}

ScopedAStatus Sensors::injectSensorData(const Event& event) {
    // operation environment data in NORMAL mode: accepted and ignored
    if (event.sensorType == SensorType::ADDITIONAL_INFO) return ScopedAStatus::ok();
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::setOperationMode(ISensors::OperationMode mode) {
    if (mode == ISensors::OperationMode::NORMAL) return ScopedAStatus::ok();
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

// The hub's period for a sensor's direct reports: the fastest of its channels
void Sensors::updateDirect(HubSensor* s) {
    int64_t period = 0;
    for (const auto& [id, ch] : mChannels) {
        auto r = ch.reports.find(s->info.sensorHandle);
        if (r != ch.reports.end() && (period == 0 || r->second.periodNs < period))
            period = r->second.periodNs;
    }
    if (period != s->directPeriodNs) {
        s->directPeriodNs = period;
        updateHub(s->hubType);
    }
}

ScopedAStatus Sensors::configDirectReport(int32_t sensorHandle, int32_t channelHandle,
                                          ISensors::RateLevel rate, int32_t* _aidl_return) {
    *_aidl_return = 0;
    std::lock_guard<std::mutex> lock(mStateLock);
    auto ch = mChannels.find(channelHandle);
    if (ch == mChannels.end()) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    if (sensorHandle == -1) {
        // every sensor of the channel off
        if (rate != ISensors::RateLevel::STOP)
            return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        ch->second.reports.clear();
        for (auto& s : mSensors) updateDirect(&s);
        return ScopedAStatus::ok();
    }
    HubSensor* s = find(sensorHandle);
    if (!s || !(s->info.flags & 0x380)) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    if (rate == ISensors::RateLevel::STOP) {
        ch->second.reports.erase(sensorHandle);
    } else if (rate == ISensors::RateLevel::NORMAL || rate == ISensors::RateLevel::FAST) {
        // 50 Hz, 200 Hz
        ch->second.reports[sensorHandle] = {rate == ISensors::RateLevel::FAST ? 5000000 : 20000000,
                                            0};
        // the report token: the events in the channel carry it
        *_aidl_return = sensorHandle;
    } else {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    updateDirect(s);
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::registerDirectChannel(const ISensors::SharedMemInfo& mem,
                                             int32_t* _aidl_return) {
    *_aidl_return = -1;
    if (mem.format != ISensors::SharedMemInfo::SharedMemFormat::SENSORS_EVENT ||
        mem.size < static_cast<int32_t>(kDirectEventSize))
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    Channel ch;
    ch.size = mem.size;
    if (mem.type == ISensors::SharedMemInfo::SharedMemType::ASHMEM) {
        if (mem.memoryHandle.fds.empty())
            return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        void* p = mmap(nullptr, ch.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                       mem.memoryHandle.fds[0].get(), 0);
        if (p == MAP_FAILED) {
            PLOG(ERROR) << "direct channel: mmap of " << ch.size << " bytes";
            return ScopedAStatus::fromServiceSpecificError(ERROR_NO_MEMORY);
        }
        ch.base = static_cast<uint8_t*>(p);
    } else if (mem.type == ISensors::SharedMemInfo::SharedMemType::GRALLOC) {
        // a BLOB buffer of mem.size bytes (AHardwareBuffer, usage SENSOR_DIRECT_DATA)
        native_handle_t* handle = ::android::makeFromAidl(mem.memoryHandle);
        AHardwareBuffer_Desc desc = {};
        desc.width = static_cast<uint32_t>(mem.size);
        desc.height = 1;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
        desc.usage = AHARDWAREBUFFER_USAGE_SENSOR_DIRECT_DATA |
                     AHARDWAREBUFFER_USAGE_CPU_READ_RARELY | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY;
        desc.stride = desc.width;
        AHardwareBuffer* buffer = nullptr;
        int ret = handle ? AHardwareBuffer_createFromHandle(
                                   &desc, handle, AHARDWAREBUFFER_CREATE_FROM_HANDLE_METHOD_CLONE,
                                   &buffer)
                         : -EINVAL;
        if (handle) native_handle_delete(handle);
        void* p = nullptr;
        if (!ret)
            ret = AHardwareBuffer_lock(buffer,
                                       AHARDWAREBUFFER_USAGE_CPU_READ_RARELY |
                                               AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,
                                       -1, nullptr, &p);
        if (ret || !p) {
            LOG(ERROR) << "direct channel: gralloc buffer of " << ch.size << " bytes: " << ret;
            if (buffer) AHardwareBuffer_release(buffer);
            return ScopedAStatus::fromServiceSpecificError(ERROR_NO_MEMORY);
        }
        ch.base = static_cast<uint8_t*>(p);
        ch.buffer = buffer;
    } else {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mStateLock);
    *_aidl_return = mNextChannel++;
    mChannels[*_aidl_return] = ch;
    LOG(INFO) << "direct channel " << *_aidl_return << ": " << ch.size << " bytes, "
              << (ch.buffer ? "gralloc" : "ashmem");
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::unregisterDirectChannel(int32_t channelHandle) {
    std::lock_guard<std::mutex> lock(mStateLock);
    auto it = mChannels.find(channelHandle);
    if (it == mChannels.end()) return ScopedAStatus::ok();
    Channel ch = it->second;
    mChannels.erase(it);
    for (auto& s : mSensors) updateDirect(&s);
    if (ch.buffer) {
        AHardwareBuffer_unlock(ch.buffer, nullptr);
        AHardwareBuffer_release(ch.buffer);
    } else {
        munmap(ch.base, ch.size);
    }
    LOG(INFO) << "direct channel " << channelHandle << " closed";
    return ScopedAStatus::ok();
}

// One event into the channels that report its sensor: the record as
// sensors_event_t has it, the channel's counter written last (a reader
// takes a record whose counter is the one it waits for)
void Sensors::writeDirect(const Event& ev) {
    for (auto& [id, ch] : mChannels) {
        auto r = ch.reports.find(ev.sensorHandle);
        if (r == ch.reports.end()) continue;
        // the hub may run faster than this report (another client's rate)
        if (r->second.lastNs && ev.timestamp - r->second.lastNs < r->second.periodNs * 9 / 10)
            continue;
        r->second.lastNs = ev.timestamp;
        if (ch.offset + kDirectEventSize > ch.size) ch.offset = 0;
        uint8_t* rec = ch.base + ch.offset;
        float data[16] = {};
        if (ev.payload.getTag() == EventPayload::Tag::vec3) {
            const auto& v = ev.payload.get<EventPayload::Tag::vec3>();
            data[0] = v.x;
            data[1] = v.y;
            data[2] = v.z;
            const int8_t status = static_cast<int8_t>(v.status);
            memcpy(&data[3], &status, 1);
        } else if (ev.payload.getTag() == EventPayload::Tag::uncal) {
            const auto& u = ev.payload.get<EventPayload::Tag::uncal>();
            const float f[6] = {u.x, u.y, u.z, u.xBias, u.yBias, u.zBias};
            memcpy(data, f, sizeof(f));
        }
        const int32_t head[3] = {static_cast<int32_t>(kDirectEventSize), r->first,
                                 static_cast<int32_t>(ev.sensorType)};
        const int32_t reserved[4] = {};
        memcpy(rec, head, 12);
        memcpy(rec + 16, &ev.timestamp, 8);
        memcpy(rec + 24, data, sizeof(data));
        memcpy(rec + 88, reserved, sizeof(reserved));
        const uint32_t counter = ++ch.counter;
        __atomic_store_n(reinterpret_cast<uint32_t*>(rec + 12), counter, __ATOMIC_RELEASE);
        ch.offset += kDirectEventSize;
    }
}

// One hub event -> the event of one Android sensor on that hub sensor; false
// for none (an on-change sensor without a change)
bool Sensors::makeEvent(const struct hf_manager_event& in, HubSensor* s, Event* event) {
    Event& out = *event;
    out.sensorHandle = s->info.sensorHandle;
    out.sensorType = s->info.type;
    out.timestamp = in.timestamp > 0 ? in.timestamp : ::android::elapsedRealtimeNano();

    switch (s->info.type) {
        case SensorType::ACCELEROMETER:
        case SensorType::GYROSCOPE:
        case SensorType::MAGNETIC_FIELD: {
            float div = in.sensor_type == kHubAccel  ? 1e3f
                        : in.sensor_type == kHubGyro ? 1e6f
                                                     : 1e2f;
            EventPayload::Vec3 v;
            v.x = static_cast<float>(in.word[0]) / div;
            v.y = static_cast<float>(in.word[1]) / div;
            v.z = static_cast<float>(in.word[2]) / div;
            // the hub's calibration state only means something for the field
            v.status = in.sensor_type == kHubMag
                               ? static_cast<SensorStatus>(std::min<int>(in.accuracy, 3))
                               : SensorStatus::ACCURACY_HIGH;
            out.payload.set<EventPayload::Tag::vec3>(v);
            break;
        }
        case SensorType::GYROSCOPE_UNCALIBRATED:
        case SensorType::MAGNETIC_FIELD_UNCALIBRATED: {
            // uncalibrated = calibrated + bias
            float div = in.sensor_type == kHubGyro ? 1e6f : 1e2f;
            EventPayload::Uncal u;
            u.xBias = static_cast<float>(in.word[3]) / div;
            u.yBias = static_cast<float>(in.word[4]) / div;
            u.zBias = static_cast<float>(in.word[5]) / div;
            u.x = static_cast<float>(in.word[0]) / div + u.xBias;
            u.y = static_cast<float>(in.word[1]) / div + u.yBias;
            u.z = static_cast<float>(in.word[2]) / div + u.zBias;
            out.payload.set<EventPayload::Tag::uncal>(u);
            break;
        }
        case SensorType::LIGHT:
        case SensorType::PROXIMITY:
        case SensorType::STEP_COUNTER: {
            float value;
            if (s->info.type == SensorType::PROXIMITY)
                value = in.word[0] ? s->info.maxRange : 0.0f;
            else if (s->info.type == SensorType::STEP_COUNTER)
                value = static_cast<float>(static_cast<uint32_t>(in.word[0]));
            else
                value = static_cast<float>(in.word[0]);
            if (s->haveLast && s->last == value) return false;
            s->haveLast = true;
            s->last = value;
            if (s->info.type == SensorType::STEP_COUNTER)
                out.payload.set<EventPayload::Tag::stepCount>(
                        static_cast<uint32_t>(in.word[0]));
            else
                out.payload.set<EventPayload::Tag::scalar>(value);
            break;
        }
        case SensorType::STEP_DETECTOR:
        case SensorType::SIGNIFICANT_MOTION:
        case SensorType::PICK_UP_GESTURE:
        case SensorType::TILT_DETECTOR:
            out.payload.set<EventPayload::Tag::scalar>(1.0f);
            break;
        case kDozeBrightness: {
            float lux = static_cast<float>(in.word[0]);
            float bin = lux > kDozeBrightLux  ? 1.0f
                        : lux < kDozeDarkLux ? 0.0f
                        : s->haveLast        ? s->last
                                             : 0.0f;
            if (s->haveLast && s->last == bin) return false;
            s->haveLast = true;
            s->last = bin;
            // private sensor types carry data[] (sensorservice reads that tag)
            EventPayload::Data d = {};
            d.values[0] = bin;
            out.payload.set<EventPayload::Tag::data>(d);
            break;
        }
        default:
            return false;
    }
    return true;
}

// One hub event -> an event for each enabled Android sensor on that hub
// sensor. One-shot sensors are off after their event.
void Sensors::convert(const struct hf_manager_event& in, std::vector<Event>* events,
                      std::vector<Event>* wakeEvents) {
    if (in.action == kHubFlushAction) {
        std::lock_guard<std::mutex> lock(mStateLock);
        auto q = mFlushes.find(in.sensor_type);
        if (q == mFlushes.end() || q->second.empty()) return;
        HubSensor* s = find(q->second.front().handle);
        ((s && (s->info.flags & kWakeUp)) ? wakeEvents : events)
                ->push_back(flushComplete(q->second.front().handle));
        q->second.pop_front();
        return;
    }
    if (in.action != HF_MANAGER_DATA_ACTION) return;
    std::lock_guard<std::mutex> lock(mStateLock);
    mHubLast[in.sensor_type] = in;
    if (in.sensor_type == kHubLight) mDozeSampled = true;
    if (in.sensor_type == kHubProx) mDozeProxSampled = true;
    if (std::find(std::begin(kMotionHubTypes), std::end(kMotionHubTypes), in.sensor_type) !=
        std::end(kMotionHubTypes)) {
        const int64_t now = ::android::elapsedRealtimeNano();
        for (auto& c : mSensors) {
            if (c.hubType != kHubMotion || !c.enabled) continue;
            const bool quiet = now - c.enabledAt < kMotionQuietNs;
            LOG(INFO) << "motion: hub type " << int(in.sensor_type) << " " << in.word[0]
                      << (quiet ? " (right after the enable: dropped)" : "");
            if (quiet) continue;
            Event out;
            out.sensorHandle = c.info.sensorHandle;
            out.sensorType = c.info.type;
            out.timestamp = now;
            EventPayload::Data d = {};
            d.values[0] = in.sensor_type;
            out.payload.set<EventPayload::Tag::data>(d);
            wakeEvents->push_back(out);
            c.enabled = false;  // one shot
            updateHub(kHubMotion);
        }
        return;
    }
    for (auto& c : mSensors) {
        if (c.hubType != in.sensor_type) continue;
        if (c.directPeriodNs > 0) {
            Event direct;
            if (makeEvent(in, &c, &direct)) writeDirect(direct);
        }
        if (!c.enabled) continue;
        if (c.hubType == kHubPickup) {
            // The hub reports the posture's changes: 1 picked up (also at
            // once when the sensor goes on while the phone is upright: in
            // the hand after the last gesture, on a stand), 2 put down. A
            // gesture is a 1 that comes neither right after the enable nor
            // without a 2 since the last 1. The hub's sensor stays on
            // meanwhile: switched off at a posture report it missed every
            // later lift until the next doze (2 of 3 lifts, user).
            const int64_t now = ::android::elapsedRealtimeNano();
            const bool up = in.word[0] == 1, was = c.upright;
            c.upright = up;
            c.lastEventAt = now;
            if (!up || was || now - c.enabledAt < kPickupQuietNs) continue;
        }
        Event out;
        if (!makeEvent(in, &c, &out)) continue;
        ((c.info.flags & kWakeUp) ? wakeEvents : events)->push_back(out);
        if ((c.info.flags & kModeMask) == kOneShot) {
            c.enabled = false;
            updateHub(c.hubType);
        }
    }
}

void Sensors::readLoop() {
    // lowest real-time priority, as AOSP's example sensors
    struct sched_param param = {.sched_priority = 1};
    if (sched_setscheduler(0, SCHED_FIFO, &param)) PLOG(WARNING) << "SCHED_FIFO";

    // the hub module loads at early-init; wait for its device all the same
    while (!mStop) {
        int fd = open(kHubDevice, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            mHubFd = fd;
            break;
        }
        PLOG(WARNING) << kHubDevice;
        sleep(1);
    }

    // EPOLLWAKEUP: the system stays awake from an event's arrival until the
    // next epoll_wait, after the wake-up events took the HAL's wake lock
    // (the hub driver's own 250 ms hold for every proximity sample is not
    // needed then)
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event want = {.events = EPOLLIN | EPOLLWAKEUP, .data = {.fd = mHubFd}};
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, mHubFd, &want)) PLOG(ERROR) << "epoll";
    struct hf_manager_event buf[32];
    while (!mStop) {
        struct epoll_event got;
        std::vector<Event> events, wakeEvents;
        if (epoll_wait(ep, &got, 1, 500) > 0) {
            ssize_t n = read(mHubFd, buf, sizeof(buf));
            for (ssize_t i = 0; n > 0 && i < n / static_cast<ssize_t>(sizeof(buf[0])); i++)
                convert(buf[i], &events, &wakeEvents);
        }
        expireFlushes(&events, &wakeEvents);
        if (!events.empty()) postEvents(events, false);
        if (!wakeEvents.empty()) postEvents(wakeEvents, true);
    }
}

// The touch controller's presses of the fingerprint area (sysfs_notify: POLLPRI)
// The doze brightness does not keep the hub's light sensor on: left on
// through the always-on display it sampled all through every suspend (the
// SoC's 26 MHz clock woken tens of times a second) and still its changes
// never arrived, the hub reports only to an awake AP: the AOD stayed at
// the level it fell asleep with (bright for 15 min in a dark room, user).
// Instead the light is read in windows: when the sensor goes on, then at
// each minute boundary of the wall clock (the AOD's clock tick has the
// system awake anyway; a timer that fires at the resume); the light in
// every second of them, the proximity sensor in all. A window:
// the light sensor on under a wake lock until its sample came (the hub
// answers an enable with one, ~0.5 s), at most 0.8 s.
// The proximity sensor too, while the doze brightness is on (the always-on
// display is up): the hub polls the TMD2755 ~65 times a second whatever
// the period asked, each poll with the 26 MHz clock (on 18 % of a suspend
// for it alone). In the windows it answers an enable in ~40 ms, so a
// covered phone's display goes off within a minute; with the display
// paused (or in a call) the doze brightness is off and the sensor runs
// all the time again.
void Sensors::dozeLoop() {
    static constexpr int64_t kSec = 1000000000LL;
    // The minute boundary on the wall clock, not an alarm: expired in a
    // suspend it fires right at the resume (the AOD's clock tick)
    int tfd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
    auto arm = [tfd] {
        struct itimerspec it = {};
        it.it_value.tv_sec = (time(nullptr) / 60 + 1) * 60;
        timerfd_settime(tfd, TFD_TIMER_ABSTIME, &it, nullptr);
    };
    arm();
    int64_t last = 0, lastLight = 0;
    bool doze = false;
    while (!mStop) {
        struct pollfd pfd = {.fd = tfd, .events = POLLIN};
        bool tick = poll(&pfd, 1, doze ? 100 : 500) > 0;
        if (tick) {
            uint64_t n;
            if (read(tfd, &n, sizeof(n)) < 0) PLOG(WARNING) << "timerfd";
            arm();
        }
        bool prox = false, kick;
        doze = false;
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            for (const auto& c : mSensors) {
                doze |= c.info.type == kDozeBrightness && c.enabled;
                prox |= c.hubType == kHubProx && c.enabled;
            }
            kick = mDozeKick;
            mDozeKick = false;
        }
        if (!doze) continue;
        int64_t boot = ::android::elapsedRealtimeNano();
        // 120 s: the wall clock set back
        if (!(kick || (boot - last >= 55 * kSec && (tick || boot - last >= 120 * kSec)))) continue;
        last = boot;
        // the light takes ~0.5 s awake: every second minute
        bool light = kick || boot - lastLight >= 110 * kSec;
        if (!light && !prox) continue;
        if (light) lastLight = boot;
        if (acquire_wake_lock(PARTIAL_WAKE_LOCK, kDozeWakeLockName) != 0) {
            usleep(100000);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            mDozeSampled = !light;
            mDozeProxSampled = !prox;
            mDozeWindow = true;
            mDozeLight = light;
            if (light) {
                // a light sensor that is on already (the screen's) gives no sample at an enable
                if (mHubPeriod.count(kHubLight))
                    hubCommand(kHubLight, HF_MANAGER_SENSOR_DISABLE, 0);
                mHubPeriod.erase(kHubLight);
                updateHub(kHubLight);
            }
            updateHub(kHubProx);
        }
        // the light's sample at most 0.8 s, the proximity's 0.2 s
        for (int i = 0; i < 80 && !mStop; i++) {
            if (mDozeSampled && (mDozeProxSampled || i >= 20)) break;
            usleep(10000);
        }
        {
            std::lock_guard<std::mutex> lock(mStateLock);
            mDozeWindow = false;
            updateHub(kHubLight);
            updateHub(kHubProx);
        }
        release_wake_lock(kDozeWakeLockName);
    }
}

void Sensors::fodLoop() {
    int fd = -1;
    unsigned last = 0;
    bool first = true;
    while (!mStop) {
        if (fd < 0 && (fd = open(kFodPress, O_RDONLY | O_CLOEXEC)) < 0) {
            sleep(1);
            continue;
        }
        char buf[64] = {};
        unsigned count = 0, x = 0, y = 0, overlap = 0;
        if (pread(fd, buf, sizeof(buf) - 1, 0) <= 0 ||
            sscanf(buf, "%u %u %u %u", &count, &x, &y, &overlap) != 4) {
            close(fd);
            fd = -1;
            sleep(1);
            continue;
        }
        if (!first && count != last) {
            std::vector<Event> events;
            {
                std::lock_guard<std::mutex> lock(mStateLock);
                for (auto& c : mSensors) {
                    if (c.hubType != kNoHub || !c.enabled) continue;
                    Event out;
                    out.sensorHandle = c.info.sensorHandle;
                    out.sensorType = c.info.type;
                    out.timestamp = ::android::elapsedRealtimeNano();
                    EventPayload::Data d = {};
                    d.values[0] = static_cast<float>(x);
                    d.values[1] = static_cast<float>(y);
                    d.values[3] = d.values[4] = static_cast<float>(overlap);
                    out.payload.set<EventPayload::Tag::data>(d);
                    events.push_back(out);
                    c.enabled = false;  // one shot
                    updateHub(kNoHub);
                }
            }
            LOG(INFO) << "finger on the fingerprint spot" << (events.empty() ? " (sensor off)" : "");
            if (!events.empty()) postEvents(events, true);
        }
        first = false;
        last = count;
        struct pollfd pfd = {.fd = fd, .events = POLLPRI | POLLERR};
        poll(&pfd, 1, 500);
    }
    if (fd >= 0) close(fd);
}

void Sensors::postEvents(const std::vector<Event>& events, bool wakeup) {
    std::lock_guard<std::mutex> lock(mWriteLock);
    if (!mEventQueue || !mEventQueue->write(events.data(), events.size())) return;
    // without the flag the framework is not woken: no wake lock for it either
    if (!mEventQueueFlag) return;
    mEventQueueFlag->wake(static_cast<uint32_t>(BnSensors::EVENT_QUEUE_FLAG_BITS_READ_AND_PROCESS));
    // held until the framework has taken its own wake lock for the events
    if (wakeup) updateWakeLock(events.size(), 0);
}

void Sensors::readWakeLockQueue() {
    while (mReadWakeLockQueueRun) {
        constexpr int64_t kReadTimeoutNs = 500 * 1000 * 1000;
        int32_t eventsHandled = 0;
        mWakeLockQueue->readBlocking(&eventsHandled, 1, 0,
                                     static_cast<uint32_t>(WAKE_LOCK_QUEUE_FLAG_BITS_DATA_WRITTEN),
                                     kReadTimeoutNs);
        updateWakeLock(0, eventsHandled);
    }
}

void Sensors::updateWakeLock(int32_t eventsWritten, int32_t eventsHandled) {
    std::lock_guard<std::mutex> lock(mWakeLockLock);
    int32_t newVal = mOutstandingWakeUpEvents + eventsWritten - eventsHandled;
    mOutstandingWakeUpEvents = newVal < 0 ? 0 : newVal;

    if (eventsWritten > 0) {
        mAutoReleaseWakeLockTime = ::android::uptimeMillis() +
                                   static_cast<uint32_t>(WAKE_LOCK_TIMEOUT_SECONDS) * 1000;
    }

    if (!mHasWakeLock && mOutstandingWakeUpEvents > 0 &&
        acquire_wake_lock(PARTIAL_WAKE_LOCK, kWakeLockName) == 0) {
        mHasWakeLock = true;
    } else if (mHasWakeLock) {
        // released anyway WAKE_LOCK_TIMEOUT_SECONDS after the last wake-up event
        if (::android::uptimeMillis() > mAutoReleaseWakeLockTime) mOutstandingWakeUpEvents = 0;
        if (mOutstandingWakeUpEvents == 0 && release_wake_lock(kWakeLockName) == 0) {
            mHasWakeLock = false;
        }
    }
}

// The touch controller's single taps in suspend (sysfs_notify: POLLPRI)
void Sensors::tapLoop() {
    int fd = -1;
    unsigned last = 0;
    bool first = true;
    while (!mStop) {
        if (fd < 0 && (fd = open(kTapCount, O_RDONLY | O_CLOEXEC)) < 0) {
            sleep(5);
            continue;
        }
        char buf[32] = {};
        unsigned count = 0;
        if (pread(fd, buf, sizeof(buf) - 1, 0) <= 0 || sscanf(buf, "%u", &count) != 1) {
            close(fd);
            fd = -1;
            sleep(5);
            continue;
        }
        if (!first && count != last) {
            std::vector<Event> events;
            {
                std::lock_guard<std::mutex> lock(mStateLock);
                for (auto& c : mSensors) {
                    if (c.hubType != kTouchTap || !c.enabled) continue;
                    Event out;
                    out.sensorHandle = c.info.sensorHandle;
                    out.sensorType = c.info.type;
                    out.timestamp = ::android::elapsedRealtimeNano();
                    EventPayload::Data d = {};
                    d.values[0] = d.values[1] = -1.0f;
                    out.payload.set<EventPayload::Tag::data>(d);
                    events.push_back(out);
                    c.enabled = false;  // one shot
                    updateHub(kTouchTap);
                }
            }
            LOG(INFO) << "single tap" << (events.empty() ? " (sensor off)" : "");
            if (!events.empty()) postEvents(events, true);
        }
        first = false;
        last = count;
        struct pollfd pfd = {.fd = fd, .events = POLLPRI | POLLERR};
        poll(&pfd, 1, 5000);
    }
    if (fd >= 0) close(fd);
}

}  // namespace aidl::android::hardware::sensors
