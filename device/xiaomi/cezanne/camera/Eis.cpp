#define LOG_TAG "cezanne.camera.eis"

#include "Eis.h"

#include <android-base/properties.h>
#include <fcntl.h>
#include <log/log.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>

#include "../sensors/hf_manager.h"

namespace cezanne::camera {

namespace {

constexpr int kGyro = 4;                        /* Android's sensor type */
constexpr int64_t kPeriodNs = 5 * 1000 * 1000;  /* 200 Hz */
constexpr double kTau = 0.5;                    /* s: the virtual camera follows this slowly */
constexpr int64_t kHistoryNs = 2000000000LL;
constexpr double kFocalScale = 0.93;             /* measured against the nominal focal length */

int64_t now(clockid_t c) {
    timespec ts;
    clock_gettime(c, &ts);
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

}  // namespace

void Eis::start() {
    if (mRun) return;
    mFd = ::open("/dev/hf_manager", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (mFd < 0) {
        ALOGE("hf_manager: %s", strerror(errno));
        return;
    }
    hf_manager_cmd cmd{};
    cmd.sensor_type = kGyro;
    cmd.action = HF_MANAGER_SENSOR_ENABLE;
    cmd.delay = kPeriodNs;
    if (::write(mFd, &cmd, sizeof(cmd)) < 0) {
        ALOGE("gyroscope on: %s", strerror(errno));
        ::close(mFd);
        mFd = -1;
        return;
    }
    /* for tuning without a rebuild: signs of the two shifts, the frame time's offset */
    mSignX = android::base::GetIntProperty("vendor.cezanne.eis.sign_x", 1) < 0 ? -1 : 1;
    mSignY = android::base::GetIntProperty("vendor.cezanne.eis.sign_y", 1) < 0 ? -1 : 1;
    mDelayNs = android::base::GetIntProperty("vendor.cezanne.eis.delay_ms", -50) * 1000000LL;
    mCalibrate = android::base::GetBoolProperty("vendor.cezanne.eis.calibrate", false);
    mLog = android::base::GetBoolProperty("vendor.cezanne.eis.log", false);
    {
        std::lock_guard<std::mutex> lock(mLock);
        mSamples.clear();
        mLastT = 0;
        mPitch = mYaw = 0;
        mHaveVirtual = false;
        mLastFrame = -1;
    }
    mRun = true;
    mThread = std::thread(&Eis::loop, this);
    ALOGI("on (signs %d %d, delay %lld ms)", mSignX, mSignY, (long long)(mDelayNs / 1000000));
}

void Eis::stop() {
    if (!mRun.exchange(false)) return;
    if (mThread.joinable()) mThread.join();
    hf_manager_cmd cmd{};
    cmd.sensor_type = kGyro;
    cmd.action = HF_MANAGER_SENSOR_DISABLE;
    if (::write(mFd, &cmd, sizeof(cmd)) < 0) ALOGW("gyroscope off: %s", strerror(errno));
    ::close(mFd);
    mFd = -1;
    ALOGI("off");
}

void Eis::loop() {
    hf_manager_event ev[32];
    while (mRun) {
        pollfd p{mFd, POLLIN, 0};
        if (poll(&p, 1, 100) <= 0) continue;
        ssize_t n = ::read(mFd, ev, sizeof(ev));
        if (n < ssize_t(sizeof(ev[0]))) continue;
        std::lock_guard<std::mutex> lock(mLock);
        for (size_t i = 0; i < size_t(n) / sizeof(ev[0]); i++) {
            if (ev[i].sensor_type != kGyro || ev[i].action != HF_MANAGER_DATA_ACTION) continue;
            const int64_t t = ev[i].timestamp;
            if (mLastT && t > mLastT && t - mLastT < 100000000LL) {
                const double dt = (t - mLastT) * 1e-9;
                /* rad/s * 1e6, the device's axes: x to the right, y up (portrait) */
                mPitch += ev[i].word[0] * 1e-6 * dt;
                mYaw += ev[i].word[1] * 1e-6 * dt;
            }
            mLastT = t;
            mSamples.push_back({t, mPitch, mYaw});
        }
        while (!mSamples.empty() && mSamples.back().t - mSamples.front().t > kHistoryNs)
            mSamples.pop_front();
    }
}

/* with mLock held */
bool Eis::angleAt(int64_t t, double* pitch, double* yaw) {
    if (mSamples.size() < 2) return false;
    if (t <= mSamples.front().t) {
        *pitch = mSamples.front().pitch;
        *yaw = mSamples.front().yaw;
        return true;
    }
    if (t >= mSamples.back().t) {
        *pitch = mSamples.back().pitch;
        *yaw = mSamples.back().yaw;
        return true;
    }
    auto hi = std::lower_bound(mSamples.begin(), mSamples.end(), t,
                               [](const Sample& s, int64_t v) { return s.t < v; });
    auto lo = hi - 1;
    const double f = double(t - lo->t) / double(hi->t - lo->t);
    *pitch = lo->pitch + (hi->pitch - lo->pitch) * f;
    *yaw = lo->yaw + (hi->yaw - lo->yaw) * f;
    return true;
}

void Eis::apply(int64_t ts, float focalPx, int sensorOrientation, int ispW, int ispH,
                float crop[4]) {
    /* the margin, always: the picture must not zoom when the gyroscope is late */
    const float mx = crop[2] * kMargin, my = crop[3] * kMargin;
    crop[0] += mx;
    crop[1] += my;
    crop[2] -= 2 * mx;
    crop[3] -= 2 * my;
    if (!mRun) return;

    std::lock_guard<std::mutex> lock(mLock);
    if (ts != mLastFrame) {     /* once per frame; its streams share the shift */
        mLastFrame = ts;
        /* the engine's clock: whichever of the two puts the frame just behind now */
        const int64_t boot = now(CLOCK_BOOTTIME), mono = now(CLOCK_MONOTONIC);
        int64_t t = ts;
        if (!(boot - ts >= 0 && boot - ts < 2000000000LL)) t = ts + (boot - mono);
        t += mDelayNs;
        double pitch, yaw;
        if (!angleAt(t, &pitch, &yaw)) {
            mDx = mDy = 0;
            return;
        }
        if (mCalibrate) {
            /*
             * Calibration run (vendor.cezanne.eis.calibrate=1): no shift, and
             * the angles around the frame's time (without the delay) to the
             * log, in microradians at -80 .. +80 ms in steps of 10: the
             * recorded video's own motion tells the delay and the signs.
             */
            char line[512];
            int n = snprintf(line, sizeof(line), "cal %lld", (long long)(t - mDelayNs));
            for (int ms = -80; ms <= 80; ms += 10) {
                double p = 0, y = 0;
                angleAt(t - mDelayNs + ms * 1000000LL, &p, &y);
                n += snprintf(line + n, sizeof(line) - n, " %d,%d", int(p * 1e6), int(y * 1e6));
            }
            ALOGI("%s", line);
            mDx = mDy = 0;
            return;
        }
        if (!mHaveVirtual) {
            mHaveVirtual = true;
            mVPitch = pitch;
            mVYaw = yaw;
        } else {
            const double dt = std::clamp((t - mVT) * 1e-9, 0.0, 0.2);
            const double a = 1.0 - std::exp(-dt / kTau);
            mVPitch += (pitch - mVPitch) * a;
            mVYaw += (yaw - mVYaw) * a;
        }
        mVT = t;
        /*
         * Measured with two clips against the log (2026-11-17/18, rear
         * camera): the frame's time is 50 ms before the engine's timestamp;
         * in the ISP's frame the picture moves by +x for a pitch (rotation
         * about the device's x) and by -y for a yaw (about y), ~0.93 of
         * the nominal focal length per radian. (The recorded frames are
         * turned by 90 degrees on their way to the encoder, CameraX's own
         * processing: a fit in their coordinates had the axes swapped, and
         * a first "fix" from it corrected the wrong way.) The front camera
         * looks the other way: both taken mirrored, not measured.
         */
        const double front = sensorOrientation == 270 ? -1.0 : 1.0;
        const double f = focalPx * kFocalScale;
        double ax = pitch - mVPitch, ay = yaw - mVYaw;
        ax = std::clamp(ax, -double(mx) / f, double(mx) / f);
        ay = std::clamp(ay, -double(my) / f, double(my) / f);
        /* never further from the real camera than the margin allows */
        mVPitch = pitch - ax;
        mVYaw = yaw - ay;
        mDx = float(front * mSignX * ax * f);
        mDy = float(-front * mSignY * ay * f);
        /* vendor.cezanne.eis.log=1: every frame's angles and shift, to check a clip against */
        if (mLog)
            ALOGI("ver %lld %d %d %.1f %.1f", (long long)ts, int(pitch * 1e6), int(yaw * 1e6), mDx,
                  mDy);
        if (++mFrames % 60 == 1)
            ALOGI("frame %u: %zu gyro samples, gyro %.1f ms behind the frame, shift %.1f %.1f px "
                  "(limit %.0f %.0f, focal %.0f px)",
                  mFrames, mSamples.size(), (t - mSamples.back().t) * 1e-6, mDx, mDy, mx, my,
                  focalPx);
    }
    crop[0] = std::clamp(crop[0] + mDx, 0.0f, float(ispW) - crop[2]);
    crop[1] = std::clamp(crop[1] + mDy, 0.0f, float(ispH) - crop[3]);
}

}  // namespace cezanne::camera
