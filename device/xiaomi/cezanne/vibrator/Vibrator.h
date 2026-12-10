/*
 * Vibrator HAL for the Awinic AW8697 LRA driver (input force feedback,
 * device "aw8697-haptics"; see Vibrator.cpp).
 */
#pragma once

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <android-base/thread_annotations.h>
#include <linux/input.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace aidl::android::hardware::vibrator {

class Vibrator : public BnVibrator {
  public:
    Vibrator();

    ndk::ScopedAStatus getCapabilities(int32_t* _aidl_return) override;
    ndk::ScopedAStatus off() override;
    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* _aidl_return) override;
    ndk::ScopedAStatus performVendorEffect(
            const VendorEffect& effect,
            const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus setAmplitude(float amplitude) override;
    ndk::ScopedAStatus setExternalControl(bool enabled) override;
    ndk::ScopedAStatus getCompositionDelayMax(int32_t* maxDelayMs) override;
    ndk::ScopedAStatus getCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedPrimitives(std::vector<CompositePrimitive>* supported) override;
    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive,
                                            int32_t* durationMs) override;
    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& composite,
                               const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus alwaysOnEnable(int32_t id, Effect effect, EffectStrength strength) override;
    ndk::ScopedAStatus alwaysOnDisable(int32_t id) override;
    ndk::ScopedAStatus getResonantFrequency(float* resonantFreqHz) override;
    ndk::ScopedAStatus getQFactor(float* qFactor) override;
    ndk::ScopedAStatus getFrequencyResolution(float* freqResolutionHz) override;
    ndk::ScopedAStatus getFrequencyMinimum(float* freqMinimumHz) override;
    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* _aidl_return) override;
    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* durationMs) override;
    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* supported) override;
    ndk::ScopedAStatus composePwle(const std::vector<PrimitivePwle>& composite,
                                   const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getFrequencyToOutputAccelerationMap(
            std::vector<FrequencyAccelerationMapEntry>* _aidl_return) override;
    ndk::ScopedAStatus getPwleV2PrimitiveDurationMaxMillis(int32_t* maxDurationMs) override;
    ndk::ScopedAStatus getPwleV2PrimitiveDurationMinMillis(int32_t* minDurationMs) override;
    ndk::ScopedAStatus getPwleV2CompositionSizeMax(int32_t* maxSize) override;
    ndk::ScopedAStatus composePwleV2(const CompositePwleV2& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) override;

  private:
    using Clock = std::chrono::steady_clock;
    // one step of a vibration: after delayMs, start the uploaded effect slot
    struct Step {
        int32_t delayMs;
        int16_t slot;
    };

    bool uploadRumble(int32_t ms, float amplitude) REQUIRES(mMutex);
    bool uploadLibrary(int16_t libId, float strength, int16_t* slot) REQUIRES(mMutex);
    void play(int16_t slot, bool start) REQUIRES(mMutex);
    std::shared_ptr<IVibratorCallback> stopLocked() REQUIRES(mMutex);
    void start(std::vector<Step> steps, int32_t totalMs,
               const std::shared_ptr<IVibratorCallback>& callback) REQUIRES(mMutex);
    static void notify(std::shared_ptr<IVibratorCallback> callback);

    int mFd = -1;
    std::mutex mMutex;
    uint64_t mGeneration GUARDED_BY(mMutex) = 0;  // bumped by every start / stop
    int16_t mRumbleSlot GUARDED_BY(mMutex) = -1;
    std::map<int16_t, int16_t> mLibrarySlots GUARDED_BY(mMutex);  // library id -> slot
    int16_t mActiveSlot GUARDED_BY(mMutex) = -1;
    float mAmplitude GUARDED_BY(mMutex) = 1.0f;
    bool mRumbling GUARDED_BY(mMutex) = false;  // on() running: setAmplitude restarts it
    Clock::time_point mRumbleEnd GUARDED_BY(mMutex);
    std::shared_ptr<IVibratorCallback> mCallback GUARDED_BY(mMutex);
};

}  // namespace aidl::android::hardware::vibrator
