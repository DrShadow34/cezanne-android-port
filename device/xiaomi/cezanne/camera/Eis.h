/*
 * Electronic video stabilisation, translation only: the hub's gyroscope
 * (a /dev/hf_manager client of our own, 200 Hz while a stabilised stream
 * runs) integrated to the camera's pitch and yaw; a frame's crop window is
 * shrunk by a margin and moved against the difference between the real
 * angle at the frame's time and a smoothed one. No roll, no rolling
 * shutter correction, no lens model.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace cezanne::camera {

class Eis {
  public:
    ~Eis() { stop(); }
    void start();
    void stop();
    bool running() const { return mRun; }

    /*
     * The crop window (x, y, w, h in ISP pixels) of a frame taken at ts (the
     * engine's timestamp, either clock), for a sensor with the given focal
     * length in ISP pixels and orientation: shrunk and shifted in place.
     */
    void apply(int64_t ts, float focalPx, int sensorOrientation, int ispW, int ispH, float crop[4]);

    static constexpr float kMargin = 0.10f;      /* of the window, each side */

  private:
    struct Sample {
        int64_t t;          /* CLOCK_BOOTTIME ns */
        double pitch, yaw;  /* rad, integrated */
    };
    void loop();
    bool angleAt(int64_t t, double* pitch, double* yaw);

    std::atomic<bool> mRun{false};
    std::thread mThread;
    int mFd = -1;
    std::mutex mLock;
    std::deque<Sample> mSamples;
    int64_t mLastT = 0;
    double mPitch = 0, mYaw = 0;
    /* the smoothed (virtual) camera, updated per frame */
    bool mHaveVirtual = false;
    double mVPitch = 0, mVYaw = 0;
    int64_t mVT = 0;
    int64_t mLastFrame = -1;
    float mDx = 0, mDy = 0;
    int mSignX = 1, mSignY = 1;
    int64_t mDelayNs = 0;
    unsigned mFrames = 0;
    bool mCalibrate = false;
    bool mLog = false;
};

}  // namespace cezanne::camera
