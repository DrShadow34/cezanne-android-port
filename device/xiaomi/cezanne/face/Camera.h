/*
 * The front camera through the camera service (the vendor NDK client): a
 * small YUV stream for the engine, upright RGB frames to a callback, and
 * optionally a preview window (the enrolment page's surface).
 */
#pragma once

#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <media/NdkImageReader.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace cezanne::face {

class Camera {
  public:
    /* an upright RGB888 frame; called on the image reader's thread */
    using FrameFn = std::function<void(const uint8_t* rgb, int w, int h)>;

    ~Camera() { stop(); }
    bool start(ANativeWindow* preview, FrameFn fn);
    void stop();
    bool failed() const { return mFailed; }

  private:
    void onImage(AImageReader* reader);
    void fail(const char* what, int code);

    static constexpr int kWidth = 640, kHeight = 480;

    std::mutex mLock;
    FrameFn mFn;
    ACameraManager* mManager = nullptr;
    ACameraDevice* mDevice = nullptr;
    AImageReader* mReader = nullptr;
    ACaptureSessionOutputContainer* mOutputs = nullptr;
    ACaptureSessionOutput* mReaderOutput = nullptr;
    ACaptureSessionOutput* mPreviewOutput = nullptr;
    ACameraOutputTarget* mReaderTarget = nullptr;
    ACameraOutputTarget* mPreviewTarget = nullptr;
    ACaptureRequest* mRequest = nullptr;
    ACameraCaptureSession* mSession = nullptr;
    int mOrientation = 0;       /* the sensor's, clockwise degrees */
    bool mFailed = false;
    std::vector<uint8_t> mRgb;
    ACameraDevice_StateCallbacks mDeviceCb{};
    ACameraCaptureSession_stateCallbacks mSessionCb{};
    AImageReader_ImageListener mListener{};
};

}  // namespace cezanne::face
