/*
 * Vibrator HAL for the Awinic AW8697 LRA, on the Arch port's driver
 * (arch-port mainline/haptics/aw8697.c), an input force-feedback device:
 *  - FF_RUMBLE: buzz for replay.length ms at strong_magnitude (on())
 *  - FF_PERIODIC + FF_CUSTOM, custom_data[0] = library id 0..9: one short
 *    waveform of the library, at |magnitude| * 2 (perform())
 * The driver takes the strength when an effect starts, so setAmplitude()
 * during on() restarts the rumble for the remaining time.
 */
#include "Vibrator.h"

#include <android-base/logging.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <thread>

namespace aidl::android::hardware::vibrator {

namespace {

constexpr char kInputName[] = "aw8697-haptics";

// The waveform library (MIUI's aw8697_haptic.bin): library id n plays wave
// n + 1 once. All are single pulses of 6..28 ms on the ~164 Hz LRA and
// unnamed, so they are mapped to Android's effects by length and strength.
struct LibraryEffect {
    Effect effect;
    int16_t libId;
    int32_t ms;
};
constexpr LibraryEffect kLibrary[] = {
        {Effect::TICK, 5, 6},           // 5.8 ms, about one cycle
        {Effect::TEXTURE_TICK, 7, 16},  // the weak wave (peak 24 of 127)
        {Effect::POP, 4, 12},
        {Effect::CLICK, 1, 14},
        {Effect::THUD, 0, 27},
        {Effect::HEAVY_CLICK, 2, 28},
};
constexpr int32_t kDoubleClickGapMs = 100;  // DOUBLE_CLICK: CLICK, gap, CLICK

const LibraryEffect* findEffect(Effect effect) {
    for (const auto& e : kLibrary) {
        if (e.effect == effect) return &e;
    }
    return nullptr;
}

float strengthScale(EffectStrength strength) {
    switch (strength) {
        case EffectStrength::LIGHT:
            return 0.5f;
        case EffectStrength::MEDIUM:
            return 0.75f;
        default:
            return 1.0f;
    }
}

int openDevice() {
    DIR* dir = opendir("/dev/input");
    if (dir == nullptr) return -1;
    int found = -1;
    while (dirent* de = readdir(dir)) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        std::string path = std::string("/dev/input/") + de->d_name;
        int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        char name[64] = {};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && !strcmp(name, kInputName)) {
            LOG(INFO) << "Using " << path;
            found = fd;
            break;
        }
        close(fd);
    }
    closedir(dir);
    return found;
}

ndk::ScopedAStatus unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace

Vibrator::Vibrator() : mFd(openDevice()) {
    if (mFd < 0) LOG(ERROR) << "No " << kInputName << " input device";
}

bool Vibrator::uploadRumble(int32_t ms, float amplitude) {
    ff_effect e = {};
    e.type = FF_RUMBLE;
    e.id = mRumbleSlot;
    e.replay.length = std::clamp(ms, 1, 0xffff);
    e.u.rumble.strong_magnitude = static_cast<uint16_t>(amplitude * 0xffff);
    if (ioctl(mFd, EVIOCSFF, &e) < 0) {
        PLOG(ERROR) << "Uploading rumble";
        return false;
    }
    mRumbleSlot = e.id;
    return true;
}

bool Vibrator::uploadLibrary(int16_t libId, float strength, int16_t* slot) {
    auto it = mLibrarySlots.find(libId);
    int16_t data = libId;  // the driver copies custom_data[0] during the upload
    ff_effect e = {};
    e.type = FF_PERIODIC;
    e.id = it == mLibrarySlots.end() ? -1 : it->second;
    e.replay.length = 1000;  // not used for library waves
    e.u.periodic.waveform = FF_CUSTOM;
    e.u.periodic.magnitude = static_cast<int16_t>(strength * 0x7fff);
    e.u.periodic.custom_len = 1;
    e.u.periodic.custom_data = &data;
    if (ioctl(mFd, EVIOCSFF, &e) < 0) {
        PLOG(ERROR) << "Uploading library effect " << libId;
        return false;
    }
    mLibrarySlots[libId] = e.id;
    *slot = e.id;
    return true;
}

void Vibrator::play(int16_t slot, bool start) {
    input_event ev = {};
    ev.type = EV_FF;
    ev.code = slot;
    ev.value = start ? 1 : 0;
    if (write(mFd, &ev, sizeof(ev)) != sizeof(ev)) PLOG(ERROR) << "Playing effect " << slot;
}

std::shared_ptr<IVibratorCallback> Vibrator::stopLocked() {
    mGeneration++;
    if (mActiveSlot >= 0) play(mActiveSlot, false);
    mActiveSlot = -1;
    mRumbling = false;
    return std::move(mCallback);
}

void Vibrator::notify(std::shared_ptr<IVibratorCallback> callback) {
    if (callback == nullptr) return;
    std::thread([callback] {
        if (!callback->onComplete().isOk()) LOG(ERROR) << "Failed to call onComplete";
    }).detach();
}

// first step now, the others and the completion callback on a thread; a later
// start / stop bumps mGeneration and so ends the thread without a callback
void Vibrator::start(std::vector<Step> steps, int32_t totalMs,
                     const std::shared_ptr<IVibratorCallback>& callback) {
    uint64_t generation = mGeneration;
    mCallback = callback;
    play(steps[0].slot, true);
    mActiveSlot = steps[0].slot;
    auto startTime = Clock::now();
    std::thread([self = ref<Vibrator>(), steps, totalMs, generation, startTime] {
        for (size_t i = 1; i < steps.size(); i++) {
            std::this_thread::sleep_until(startTime + std::chrono::milliseconds(steps[i].delayMs));
            std::lock_guard lock(self->mMutex);
            if (self->mGeneration != generation) return;
            self->play(steps[i].slot, true);
            self->mActiveSlot = steps[i].slot;
        }
        std::this_thread::sleep_until(startTime + std::chrono::milliseconds(totalMs));
        std::shared_ptr<IVibratorCallback> callback;
        {
            std::lock_guard lock(self->mMutex);
            if (self->mGeneration != generation) return;
            self->mActiveSlot = -1;
            self->mRumbling = false;
            callback = std::move(self->mCallback);
        }
        notify(callback);
    }).detach();
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                    IVibrator::CAP_AMPLITUDE_CONTROL;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    std::shared_ptr<IVibratorCallback> callback;
    {
        std::lock_guard lock(mMutex);
        callback = stopLocked();
    }
    notify(callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (timeoutMs <= 0) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    std::shared_ptr<IVibratorCallback> previous;
    {
        std::lock_guard lock(mMutex);
        if (mFd < 0) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        previous = stopLocked();
        if (!uploadRumble(timeoutMs, mAmplitude)) {
            notify(previous);
            return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
        }
        mRumbling = true;
        mRumbleEnd = Clock::now() + std::chrono::milliseconds(timeoutMs);
        start({{0, mRumbleSlot}}, timeoutMs, callback);
    }
    notify(previous);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    const LibraryEffect* e = findEffect(effect == Effect::DOUBLE_CLICK ? Effect::CLICK : effect);
    if (e == nullptr) return unsupported();
    std::shared_ptr<IVibratorCallback> previous;
    {
        std::lock_guard lock(mMutex);
        if (mFd < 0) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        previous = stopLocked();
        int16_t slot;
        if (!uploadLibrary(e->libId, strengthScale(strength), &slot)) {
            notify(previous);
            return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
        }
        std::vector<Step> steps = {{0, slot}};
        int32_t total = e->ms;
        if (effect == Effect::DOUBLE_CLICK) {
            steps.push_back({e->ms + kDoubleClickGapMs, slot});
            total = 2 * e->ms + kDoubleClickGapMs;
        }
        start(steps, total, callback);
        *_aidl_return = total;
    }
    notify(previous);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    _aidl_return->clear();
    for (const auto& e : kLibrary) _aidl_return->push_back(e.effect);
    _aidl_return->push_back(Effect::DOUBLE_CLICK);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    if (amplitude <= 0.0f || amplitude > 1.0f) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard lock(mMutex);
    mAmplitude = amplitude;
    if (mRumbling) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(mRumbleEnd -
                                                                          Clock::now());
        if (left.count() > 0 && uploadRumble(static_cast<int32_t>(left.count()), amplitude)) {
            play(mRumbleSlot, true);
        }
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::performVendorEffect(const VendorEffect&,
                                                 const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>* supported) {
    supported->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive, int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>&,
                                     const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) {
    _aidl_return->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t, Effect, EffectStrength) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getQFactor(float*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* supported) {
    supported->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>&,
                                         const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getFrequencyToOutputAccelerationMap(
        std::vector<FrequencyAccelerationMapEntry>*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMaxMillis(int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMinMillis(int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::getPwleV2CompositionSizeMax(int32_t*) {
    return unsupported();
}

ndk::ScopedAStatus Vibrator::composePwleV2(const CompositePwleV2&,
                                           const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}

}  // namespace aidl::android::hardware::vibrator
