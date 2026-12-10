/*
 * GNSS HAL of the Redmi K30 Ultra (cezanne): IGnss over our own receiver
 * (receiver/, the Arch port's cezanne-gnssd), which drives the CONNSYS GNSS
 * DSPs through /dev/gpsdl0 (L1) and /dev/gpsdl1 (L5).
 */
#pragma once

#include <aidl/android/hardware/gnss/BnGnss.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

struct fix;

namespace aidl::android::hardware::gnss {

class Gnss : public BnGnss {
  public:
    Gnss();
    ~Gnss() override;

    ndk::ScopedAStatus setCallback(const std::shared_ptr<IGnssCallback>& callback) override;
    ndk::ScopedAStatus start() override;
    ndk::ScopedAStatus stop() override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus injectTime(int64_t timeMs, int64_t timeReferenceMs,
                                  int uncertaintyMs) override;
    ndk::ScopedAStatus injectLocation(const GnssLocation& location) override;
    ndk::ScopedAStatus injectBestLocation(const GnssLocation& location) override;
    ndk::ScopedAStatus deleteAidingData(GnssAidingData aidingDataFlags) override;
    ndk::ScopedAStatus setPositionMode(const PositionModeOptions& options) override;
    ndk::ScopedAStatus startSvStatus() override;
    ndk::ScopedAStatus stopSvStatus() override;
    ndk::ScopedAStatus startNmea() override;
    ndk::ScopedAStatus stopNmea() override;

    // no extensions: the framework goes without them
    ndk::ScopedAStatus getExtensionPsds(std::shared_ptr<IGnssPsds>* out) override;
    ndk::ScopedAStatus getExtensionGnssConfiguration(
            std::shared_ptr<IGnssConfiguration>* out) override;
    ndk::ScopedAStatus getExtensionGnssPowerIndication(
            std::shared_ptr<IGnssPowerIndication>* out) override;
    ndk::ScopedAStatus getExtensionGnssMeasurement(
            std::shared_ptr<IGnssMeasurementInterface>* out) override;
    ndk::ScopedAStatus getExtensionGnssBatching(std::shared_ptr<IGnssBatching>* out) override;
    ndk::ScopedAStatus getExtensionGnssGeofence(std::shared_ptr<IGnssGeofence>* out) override;
    ndk::ScopedAStatus getExtensionGnssNavigationMessage(
            std::shared_ptr<IGnssNavigationMessageInterface>* out) override;
    ndk::ScopedAStatus getExtensionAGnss(std::shared_ptr<IAGnss>* out) override;
    ndk::ScopedAStatus getExtensionAGnssRil(std::shared_ptr<IAGnssRil>* out) override;
    ndk::ScopedAStatus getExtensionGnssDebug(std::shared_ptr<IGnssDebug>* out) override;
    ndk::ScopedAStatus getExtensionGnssVisibilityControl(
            std::shared_ptr<visibility_control::IGnssVisibilityControl>* out) override;
    ndk::ScopedAStatus getExtensionGnssAntennaInfo(
            std::shared_ptr<IGnssAntennaInfo>* out) override;
    ndk::ScopedAStatus getExtensionMeasurementCorrections(
            std::shared_ptr<measurement_corrections::IMeasurementCorrectionsInterface>* out)
            override;
    ndk::ScopedAStatus getExtensionGnssAssistanceInterface(
            std::shared_ptr<gnss_assistance::IGnssAssistanceInterface>* out) override;

  private:
    // the receiver runs from start() until kIdleS after the last stop()
    void manager();
    void runReceiver();
    void runOrbits();
    bool startPosition(double pos[3], double* unc, double* clockHz);
    bool startPositionGuess(double pos[3], double* unc, double* clockHz);
    void saveState(double lat, double lon, double alt, double clockHz);
    void reportFix(const struct fix& f);
    static void onFix(struct fix* f, void* data);
    static void onState(const char* text, void* data);

    std::mutex mLock;
    std::condition_variable mCond;
    std::shared_ptr<IGnssCallback> mCallback;
    bool mStarted = false;    // the framework's session
    bool mSvStatus = true, mNmea = true;
    bool mExit = false;
    bool mRunning = false;    // the receiver thread
    int64_t mStopAt = 0;      // elapsed ns when the idle receiver goes off, 0: none
    volatile int mStop = 0;   // the session's stop flag
    volatile int mRunStop = 0;  // the current receiver run's (mStop, or a restart)
    bool mRestart = false;    // run again with a better start position
    double mRunUnc = 0;       // the current run's start uncertainty, m
    std::atomic<bool> mClockKnown{false};  // the TCXO offset from a saved fix
    int mClockTry = 0;        // clock hypothesis while unknown (kClockTries)
    int64_t mTryT0 = 0;       // elapsed ns the current run started
    std::thread mManager, mReceiver, mOrbits;

    // the framework's injected location (network / fused): the start position
    bool mHaveInjected = false;
    double mInjLat = 0, mInjLon = 0, mInjAlt = 0, mInjAcc = 0;
    int64_t mInjAt = 0;       // elapsed ns

    // the running session
    bool mHaveFix = false;
    double mLat = 0, mLon = 0, mAlt = 0, mClockHz = 0;
    int64_t mLastSave = 0, mT0 = 0;
};

}  // namespace aidl::android::hardware::gnss
