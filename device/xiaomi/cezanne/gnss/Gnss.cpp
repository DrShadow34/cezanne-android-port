/*
 * GNSS HAL of the Redmi K30 Ultra (cezanne). The receiver (receiver/, the
 * Arch port's cezanne-gnssd: DSP boot, acquisition aiding from broadcast
 * orbits, tracking, navigation messages, PVT) runs in a thread from start()
 * until kIdleS after the last stop(), as the Arch service kept it for
 * GeoClue. Orbits: the satellites' own messages (decoded, cached) and the
 * IGS daily broadcast files (BKG mirror, yesterday + today, fetched again
 * after an hour). Start position: the framework's injected location, else
 * the last fix, else a guess from the time zone offset.
 */
#define LOG_TAG "android.hardware.gnss-service.cezanne"

#include "Gnss.h"

#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <hardware_legacy/power.h>
#include <utils/SystemClock.h>
#include <zlib.h>

extern "C" {
#include "receiver/gnss.h"
}

namespace aidl::android::hardware::gnss {

namespace {

constexpr const char* kFirmware = "/vendor/firmware/mediatek/cezanne";
constexpr const char* kCache = "/data/vendor/gnss";
constexpr const char* kOrbits = "/data/vendor/gnss/brdc.rnx";
constexpr const char* kState = "/data/vendor/gnss/last-fix";
constexpr const char* kWakeLock = "cezanne_gnss";
constexpr int kIdleS = 30;          // receiver on after the last stop()
constexpr double kSpeed = 30.0;     // m/s assumed travel since a position (start uncertainty)
constexpr double kMaxAge = 3600;    // s before the orbit files are fetched again
constexpr int64_t kNsPerS = 1000000000LL;
constexpr double kClockUnknownUnc = 750e3;  // m: see startPosition()
// Clock (TCXO offset at L1, Hz) hypotheses while it is unknown: the window
// is at most +-1000 Hz and the oscillator has read 0.1..0.8 ppm (Arch:
// receiver clock drift +30..+250 m/s, up to ~1300 Hz). The Arch receiver
// always started from a known clock (MIUI's FE10 aiding, then its last fix);
// here each hypothesis gets kClockTryS (longer while channels are locked),
// the first fix saves the real one. The oscillator is the 26 MHz crystal the
// modem's AFC holds on frequency once it is registered (+25..+80 Hz then);
// without the modem it ran 14 ppm slow (~+22 kHz), outside any window.
constexpr double kClockTries[] = {0, 1000, -1000, 2000, -2000, 3000};
constexpr int kClockTryS = 45;

// GPS time (s) -> UTC (ms since 1970)
int64_t utcMillis(double tGps) {
    return std::llround((tGps + 315964800.0 - gnss_leap) * 1000.0);
}

// kOrbits = yesterday's + today's records (UTC days) under today's header: the
// download is cezanne-gnss-orbits' (a HAL may not use the network; init
// starts it when vendor.cezanne.gnss.fetch changes). Waits for the file to
// be renewed, as long as the two downloads may take.
void refreshOrbits() {
    struct stat st;
    time_t before = 0;
    if (!stat(kOrbits, &st)) {
        if (time(nullptr) - st.st_mtime < kMaxAge) return;
        before = st.st_mtime;
    }
    ::android::base::SetProperty("vendor.cezanne.gnss.fetch", std::to_string(time(nullptr)));
    for (int i = 0; i < 130; i++) {
        usleep(500000);
        if (!stat(kOrbits, &st) && st.st_mtime != before) {
            LOG(INFO) << "orbits: renewed, " << st.st_size << " bytes";
            return;
        }
        if (i > 4 && ::android::base::GetProperty("init.svc.vendor.cezanne-gnss-orbits", "") ==
                             "stopped")
            break;
    }
    LOG(INFO) << "orbits: not renewed";
}

GnssConstellationType constellation(char sys) {
    switch (sys) {
        case 'G': return GnssConstellationType::GPS;
        case 'J': return GnssConstellationType::QZSS;
        case 'E': return GnssConstellationType::GALILEO;
        case 'C': return GnssConstellationType::BEIDOU;
        case 'R': return GnssConstellationType::GLONASS;
        default: return GnssConstellationType::UNKNOWN;
    }
}

// the signal the L1 DSP tracks per system
double carrierHz(char sys) {
    return sys == 'C' ? 1561.098e6 : sys == 'R' ? 1602.0e6 : 1575.42e6;
}

}  // namespace

Gnss::Gnss() {
    mkdir(kCache, 0770);
    // debugging: vendor.gnss.debug.run_s runs the receiver that long from the
    // service's start, without a session (as the idle time after a stop())
    int run = ::android::base::GetIntProperty("vendor.gnss.debug.run_s", 0, 0, 86400);
    if (run > 0) mStopAt = ::android::elapsedRealtimeNano() + run * kNsPerS;
    mManager = std::thread(&Gnss::manager, this);
}

Gnss::~Gnss() {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mExit = true;
    }
    mCond.notify_all();
    mManager.join();
}

ndk::ScopedAStatus Gnss::setCallback(const std::shared_ptr<IGnssCallback>& callback) {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mCallback = callback;
    }
    if (callback) {
        callback->gnssSetCapabilitiesCb(0);
        IGnssCallback::GnssSystemInfo info = {.yearOfHw = 2020, .name = "cezanne-gnssd"};
        callback->gnssSetSystemInfoCb(info);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::start() {
    std::shared_ptr<IGnssCallback> cb;
    bool wantLocation;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (mStarted) return ndk::ScopedAStatus::ok();
        mStarted = true;
        mStopAt = 0;
        cb = mCallback;
        wantLocation = !mHaveInjected ||
                       ::android::elapsedRealtimeNano() - mInjAt > 600 * kNsPerS;
    }
    mCond.notify_all();
    LOG(INFO) << "start";
    if (cb) {
        cb->gnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_BEGIN);
        // a fresh rough position narrows the acquisition windows
        if (wantLocation) cb->gnssRequestLocationCb(false, false);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stop() {
    std::shared_ptr<IGnssCallback> cb;
    int64_t idle;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mStarted) return ndk::ScopedAStatus::ok();
        mStarted = false;
        // debugging (screen off / unplugged tests): vendor.gnss.debug.idle_s holds it longer
        idle = ::android::base::GetIntProperty("vendor.gnss.debug.idle_s", kIdleS, 0, 86400);
        mStopAt = ::android::elapsedRealtimeNano() + idle * kNsPerS;
        cb = mCallback;
    }
    mCond.notify_all();
    LOG(INFO) << "stop (receiver off in " << idle << " s unless started again)";
    if (cb) cb->gnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_END);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::close() {
    stop();
    std::lock_guard<std::mutex> lock(mLock);
    mCallback = nullptr;
    return ndk::ScopedAStatus::ok();
}

// the system clock (NTP / network time) is what the receiver uses
// The framework's NTP time (at an elapsedRealtime): the receiver's time base
// is the system clock + its error by it (Android sets the system clock only
// when it is far off; it was 0.1 s behind, 5 navigation bits). Only a fresh
// sample: the framework passes on its last one (from boot, hours old), and
// its age counts at the crystal's rate (-14 ppm without the modem's AFC:
// 50 ms per hour). The receiver works with the system clock too (its time
// of week comes from the navigation data); this only refines the start.
constexpr int64_t kNtpMaxAgeMs = 15 * 60 * 1000;

ndk::ScopedAStatus Gnss::injectTime(int64_t timeMs, int64_t timeReferenceMs, int uncertaintyMs) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    double age = ::android::elapsedRealtimeNano() / 1e6 - timeReferenceMs;
    double off = (timeMs + age) / 1000.0 - (ts.tv_sec + ts.tv_nsec / 1e9);
    if (uncertaintyMs > 1000 || std::fabs(off) > 600 || age > kNtpMaxAgeMs) {
        LOG(INFO) << "NTP time not used: " << std::lround(-off * 1000) << " ms off +- "
                  << uncertaintyMs << " ms, " << std::lround(age / 60000) << " min old";
        return ndk::ScopedAStatus::ok();
    }
    gnss_time_offset = off;
    LOG(INFO) << "NTP time: system clock " << std::lround(-off * 1000) << " ms off (+- "
              << uncertaintyMs << " ms)";
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectLocation(const GnssLocation& location) {
    if (!(location.gnssLocationFlags & GnssLocation::HAS_LAT_LONG))
        return ndk::ScopedAStatus::ok();
    std::lock_guard<std::mutex> lock(mLock);
    mHaveInjected = true;
    mInjLat = location.latitudeDegrees;
    mInjLon = location.longitudeDegrees;
    mInjAlt = location.gnssLocationFlags & GnssLocation::HAS_ALTITUDE ? location.altitudeMeters
                                                                       : 200.0;
    mInjAcc = location.gnssLocationFlags & GnssLocation::HAS_HORIZONTAL_ACCURACY
                      ? location.horizontalAccuracyMeters
                      : 5000.0;
    mInjAt = ::android::elapsedRealtimeNano();
    if (location.elapsedRealtime.flags & ElapsedRealtime::HAS_TIMESTAMP_NS)
        mInjAt = location.elapsedRealtime.timestampNs;
    LOG(INFO) << "injected location +- " << std::lround(mInjAcc) << " m";
    // a run searching blind (the framework's location often comes ~30 s after
    // start()) starts over from it: the acquisition windows shrink with it
    if (mRunning && !mHaveFix && !mRestart && mRunUnc > 100e3 && mInjAcc < 10e3 &&
        (mClockKnown || mRunUnc > kClockUnknownUnc * 1.5)) {
        LOG(INFO) << "receiver restarts from the injected location";
        mRestart = true;
        mRunStop = 1;
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectBestLocation(const GnssLocation& location) {
    return injectLocation(location);
}

// effective at the receiver's next start
ndk::ScopedAStatus Gnss::deleteAidingData(GnssAidingData flags) {
    int f = static_cast<int>(flags);
    LOG(INFO) << "delete aiding data " << std::hex << f;
    if (f & (static_cast<int>(GnssAidingData::EPHEMERIS) | static_cast<int>(GnssAidingData::ALMANAC))) {
        unlink((std::string(kCache) + "/decoded.json").c_str());
        unlink(kOrbits);
    }
    if (f & static_cast<int>(GnssAidingData::POSITION)) {
        unlink(kState);
        std::lock_guard<std::mutex> lock(mLock);
        mHaveInjected = false;
    }
    return ndk::ScopedAStatus::ok();
}

// the framework spaces the fixes itself (no scheduling capability)
ndk::ScopedAStatus Gnss::setPositionMode(const PositionModeOptions&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startSvStatus() {
    std::lock_guard<std::mutex> lock(mLock);
    mSvStatus = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopSvStatus() {
    std::lock_guard<std::mutex> lock(mLock);
    mSvStatus = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startNmea() {
    std::lock_guard<std::mutex> lock(mLock);
    mNmea = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopNmea() {
    std::lock_guard<std::mutex> lock(mLock);
    mNmea = false;
    return ndk::ScopedAStatus::ok();
}

#define NO_EXTENSION(method, type)                                       \
    ndk::ScopedAStatus Gnss::method(std::shared_ptr<type>* out) {        \
        *out = nullptr;                                                  \
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION); \
    }
NO_EXTENSION(getExtensionPsds, IGnssPsds)
NO_EXTENSION(getExtensionGnssConfiguration, IGnssConfiguration)
NO_EXTENSION(getExtensionGnssPowerIndication, IGnssPowerIndication)
NO_EXTENSION(getExtensionGnssMeasurement, IGnssMeasurementInterface)
NO_EXTENSION(getExtensionGnssBatching, IGnssBatching)
NO_EXTENSION(getExtensionGnssGeofence, IGnssGeofence)
NO_EXTENSION(getExtensionGnssNavigationMessage, IGnssNavigationMessageInterface)
NO_EXTENSION(getExtensionAGnss, IAGnss)
NO_EXTENSION(getExtensionAGnssRil, IAGnssRil)
NO_EXTENSION(getExtensionGnssDebug, IGnssDebug)
NO_EXTENSION(getExtensionGnssVisibilityControl, visibility_control::IGnssVisibilityControl)
NO_EXTENSION(getExtensionGnssAntennaInfo, IGnssAntennaInfo)
NO_EXTENSION(getExtensionMeasurementCorrections,
             measurement_corrections::IMeasurementCorrectionsInterface)
NO_EXTENSION(getExtensionGnssAssistanceInterface, gnss_assistance::IGnssAssistanceInterface)
#undef NO_EXTENSION

// receiver on while started or within kIdleS of the last stop
void Gnss::manager() {
    std::unique_lock<std::mutex> lock(mLock);
    for (;;) {
        bool want = !mExit && (mStarted || (mStopAt &&
                                            ::android::elapsedRealtimeNano() < mStopAt));
        if (want && !mRunning) {
            mRunning = true;
            mStop = 0;
            mHaveFix = false;
            acquire_wake_lock(PARTIAL_WAKE_LOCK, kWakeLock);
            mReceiver = std::thread(&Gnss::runReceiver, this);
            mOrbits = std::thread(&Gnss::runOrbits, this);
        } else if (!want && mRunning) {
            mStop = 1;
            mRunStop = 1;
            mCond.notify_all();
            lock.unlock();
            mReceiver.join();
            mOrbits.join();
            lock.lock();
            mRunning = false;
            mStopAt = 0;
            release_wake_lock(kWakeLock);
        }
        if (mExit && !mRunning) return;
        if (mStopAt && !mStarted)
            mCond.wait_for(lock, std::chrono::nanoseconds(
                                         std::max<int64_t>(0, mStopAt -
                                                                      ::android::elapsedRealtimeNano())));
        else
            mCond.wait(lock);
    }
}

// the orbit download in the background (the receiver reloads the file when it changes)
void Gnss::runOrbits() {
    std::unique_lock<std::mutex> lock(mLock);
    while (!mStop) {
        lock.unlock();
        refreshOrbits();
        lock.lock();
        mCond.wait_for(lock, std::chrono::minutes(10), [this] { return mStop != 0; });
    }
}

// The receiver's Doppler window is 260 Hz + 1 Hz per km of start uncertainty
// (at most 1000 Hz) around the predicted Doppler + the clock offset. Without a
// known offset (no fix saved yet: the TCXO has read up to +710 Hz at L1) a
// precise start position (the framework's, +- 11 m) left 260 Hz and the DSP
// never locked: the uncertainty stays at 750 km then, the full window.
bool Gnss::startPosition(double pos[3], double* unc, double* clockHz) {
    bool ok = startPositionGuess(pos, unc, clockHz);
    if (!mClockKnown) {
        *unc = std::fmax(*unc, kClockUnknownUnc);
        constexpr int n = sizeof(kClockTries) / sizeof(*kClockTries);
        *clockHz = kClockTries[mClockTry % n];
    }
    return ok;
}

bool Gnss::startPositionGuess(double pos[3], double* unc, double* clockHz) {
    *clockHz = 0;
    mClockKnown = false;
    int64_t now = ::android::elapsedRealtimeNano();
    // the last fix: its clock (TCXO offset) also when the position comes from elsewhere
    double lat = 0, lon = 0, alt = 0, t = 0, clock = 0;
    bool haveState = false;
    {
        std::ifstream f(kState);
        haveState = static_cast<bool>(f >> lat >> lon >> alt >> t >> clock);
    }
    if (haveState) {
        *clockHz = clock;
        mClockKnown = true;
    }
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (mHaveInjected && now - mInjAt < 3600 * kNsPerS) {
            double age = (now - mInjAt) / 1e9;
            geo2ecef(mInjLat, mInjLon, mInjAlt, pos);
            *unc = std::fmin(2e6, std::fmax(50.0, mInjAcc) + kSpeed * age);
            return true;
        }
    }
    if (haveState) {
        geo2ecef(lat, lon, alt, pos);
        *unc = std::fmin(2e6, 30 + kSpeed * std::fmax(0, real_s() - t));
        return true;
    }
    // nothing known: the time zone's offset as longitude, mid latitudes
    time_t tnow = time(nullptr);
    struct tm tm;
    localtime_r(&tnow, &tm);
    geo2ecef(40.0, tm.tm_gmtoff / 3600.0 * 15.0, 200.0, pos);
    *unc = 2e6;
    return true;
}

void Gnss::saveState(double lat, double lon, double alt, double clockHz) {
    std::string tmp = std::string(kState) + ".new";
    {
        std::ofstream f(tmp, std::ios::trunc);
        f.precision(17);
        f << lat << ' ' << lon << ' ' << alt << ' ' << real_s() << ' ' << clockHz << '\n';
        if (!f.good()) return;
    }
    rename(tmp.c_str(), kState);
}

void Gnss::runReceiver() {
    std::string mode = ::android::base::GetProperty("persist.vendor.gnss.mode", "balanced");
    // debugging: every DSP frame ("utc link dir id hex"), for the Arch port's tools
    // (mainline/gnss/tools: fe30-events.py for interference)
    if (!dsp_log && ::android::base::GetBoolProperty("persist.vendor.gnss.framelog", false))
        dsp_log = fopen("/data/vendor/gnss/frames.log", "ae");
    mT0 = ::android::elapsedRealtimeNano();
    mLastSave = mT0;
    for (;;) {
        double pos[3], unc, clock;
        startPosition(pos, &unc, &clock);
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (mStop) break;
            mRunUnc = unc;
            mRunStop = 0;
            mRestart = false;
        }
        LOG(INFO) << "receiver on: start +- " << std::lround(unc / 1000) << " km, clock "
                  << std::lround(clock) << " Hz" << (mClockKnown ? "" : " (unknown: searching)")
                  << ", mode " << mode;
        mTryT0 = ::android::elapsedRealtimeNano();
        struct receiver_cb cb = {onFix, onState, this};
        struct receiver* r =
                receiver_new(kOrbits, pos, unc, clock, kFirmware, kCache, mode.c_str(), cb);
        int ret = receiver_run(r, &mRunStop, 0);
        receiver_free(r);
        std::unique_lock<std::mutex> lock(mLock);
        if (mStop) break;
        if (mRestart) continue;
        // ended by itself (a link that would not open, a DSP that did not boot):
        // again in a while, the session still wants it
        LOG(WARNING) << "receiver ended (" << ret << "), again in 5 s";
        if (mCond.wait_for(lock, std::chrono::seconds(5), [this] { return mStop != 0; })) break;
    }
    if (mHaveFix) saveState(mLat, mLon, mAlt, mClockHz);
    LOG(INFO) << "receiver off";
}

// also the clock search: the receiver reports its state every 10 s
void Gnss::onState(const char* text, void* data) {
    auto* self = static_cast<Gnss*>(data);
    LOG(INFO) << text;
    // channels locked: the clock is close enough, stay with it
    int planned = 0, locked = 0;
    bool locking = sscanf(text, "%*d s: %d planned, %d locked", &planned, &locked) == 2 && locked > 0;
    std::lock_guard<std::mutex> lock(self->mLock);
    if (!self->mClockKnown && !self->mHaveFix && !self->mRestart && self->mTryT0 && !locking &&
        ::android::elapsedRealtimeNano() - self->mTryT0 > kClockTryS * kNsPerS) {
        self->mClockTry++;
        LOG(INFO) << "no lock: the next clock hypothesis";
        self->mRestart = true;
        self->mRunStop = 1;
    }
}

void Gnss::onFix(struct fix* f, void* data) {
    auto* self = static_cast<Gnss*>(data);
    int64_t now = ::android::elapsedRealtimeNano();
    if (!self->mHaveFix)
        LOG(INFO) << "first fix after " << (now - self->mT0) / kNsPerS << " s, " << f->nused
                  << " satellites";
    self->mHaveFix = true;
    self->mLat = f->lat;
    self->mLon = f->lon;
    self->mAlt = f->alt;
    self->mClockHz = f->clock_hz;
    if (now - self->mLastSave > 60 * kNsPerS) {
        self->saveState(f->lat, f->lon, f->alt, f->clock_hz);
        self->mLastSave = now;
    }
    self->reportFix(*f);
}

void Gnss::reportFix(const struct fix& f) {
    std::shared_ptr<IGnssCallback> cb;
    bool sv, nmea;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mStarted || !mCallback) return;  // idle after stop(): nothing reported
        cb = mCallback;
        sv = mSvStatus;
        nmea = mNmea;
    }
    // the fix's age: the receiver computes it right after the epoch
    double latency = std::fmax(0, std::fmin(5, gps_now() - f.t));
    int64_t at = ::android::elapsedRealtimeNano() - std::llround(latency * 1e9);

    GnssLocation loc;
    loc.gnssLocationFlags = GnssLocation::HAS_LAT_LONG | GnssLocation::HAS_ALTITUDE |
                            GnssLocation::HAS_HORIZONTAL_ACCURACY |
                            GnssLocation::HAS_VERTICAL_ACCURACY;
    loc.latitudeDegrees = f.lat;
    loc.longitudeDegrees = f.lon;
    loc.altitudeMeters = f.alt;  // ellipsoidal, as Android's Location
    loc.horizontalAccuracyMeters = f.acc;
    loc.verticalAccuracyMeters =
            f.hdop > 0 && f.vdop > 0 ? f.acc * f.vdop / f.hdop : f.acc * 1.5;
    if (f.has_speed) {
        loc.gnssLocationFlags |= GnssLocation::HAS_SPEED | GnssLocation::HAS_SPEED_ACCURACY;
        loc.speedMetersPerSec = f.speed;
        loc.speedAccuracyMetersPerSecond = 0.5;  // single-epoch noise at rest ~0.35 m/s
    }
    if (f.has_course) {
        loc.gnssLocationFlags |= GnssLocation::HAS_BEARING | GnssLocation::HAS_BEARING_ACCURACY;
        loc.bearingDegrees = f.course;
        loc.bearingAccuracyDegrees =
                f.has_speed && f.speed > 0.5 ? std::fmax(5.0, atan2(0.5, f.speed) * 180 / M_PI)
                                             : 90.0;
    }
    loc.timestampMillis = utcMillis(f.t);
    loc.elapsedRealtime.flags =
            ElapsedRealtime::HAS_TIMESTAMP_NS | ElapsedRealtime::HAS_TIME_UNCERTAINTY_NS;
    loc.elapsedRealtime.timestampNs = at;
    loc.elapsedRealtime.timeUncertaintyNs = 1e6;
    cb->gnssLocationCb(loc);

    if (sv) {
        std::vector<IGnssCallback::GnssSvInfo> list;
        for (int i = 0; i < f.nused; i++) {
            const struct sat_cn& s = f.used[i];
            IGnssCallback::GnssSvInfo info;
            info.constellation = constellation(s.sys);
            info.svid = s.sys == 'J' && s.prn < 100 ? s.prn + 192 : s.prn;
            info.cN0Dbhz = s.cn;
            info.basebandCN0DbHz = s.cn;
            info.carrierFrequencyHz = std::llround(carrierHz(s.sys));
            info.svFlag = static_cast<int>(IGnssCallback::GnssSvFlags::USED_IN_FIX) |
                          static_cast<int>(IGnssCallback::GnssSvFlags::HAS_EPHEMERIS_DATA) |
                          static_cast<int>(IGnssCallback::GnssSvFlags::HAS_CARRIER_FREQUENCY);
            GnssSignalType sig;
            sig.constellation = info.constellation;
            sig.carrierFrequencyHz = carrierHz(s.sys);
            sig.codeType = s.sys == 'C' ? GnssSignalType::CODE_TYPE_I
                           : s.sys == 'E' ? GnssSignalType::CODE_TYPE_C
                                          : GnssSignalType::CODE_TYPE_C;
            info.signalType = sig;
            list.push_back(info);
        }
        cb->gnssSvStatusCb(list);
    }
    if (nmea) {
        char gga[256], rmc[256];
        nmea_gga(&f, gga, sizeof(gga));
        nmea_rmc(&f, rmc, sizeof(rmc));
        int64_t ms = utcMillis(f.t);
        cb->gnssNmeaCb(ms, gga);
        cb->gnssNmeaCb(ms, rmc);
    }
}

}  // namespace aidl::android::hardware::gnss
