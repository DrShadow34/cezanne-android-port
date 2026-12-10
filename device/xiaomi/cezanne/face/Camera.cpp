#define LOG_TAG "cezanne-face"

#include "Camera.h"

#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <log/log.h>
#include <media/NdkImage.h>

#include <algorithm>

namespace cezanne::face {

namespace {

inline uint8_t clip(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

}  // namespace

void Camera::fail(const char* what, int code) {
    ALOGE("camera: %s: %d", what, code);
    mFailed = true;
}

bool Camera::start(ANativeWindow* preview, FrameFn fn) {
    mFn = std::move(fn);
    mFailed = false;
    mManager = ACameraManager_create();
    if (!mManager) return false;

    /* the front camera and its sensor orientation */
    ACameraIdList* ids = nullptr;
    std::string id;
    if (ACameraManager_getCameraIdList(mManager, &ids) != ACAMERA_OK || !ids) {
        fail("id list", -1);
        return false;
    }
    for (int i = 0; i < ids->numCameras && id.empty(); i++) {
        ACameraMetadata* chars = nullptr;
        if (ACameraManager_getCameraCharacteristics(mManager, ids->cameraIds[i], &chars) !=
            ACAMERA_OK)
            continue;
        ACameraMetadata_const_entry e{};
        if (ACameraMetadata_getConstEntry(chars, ACAMERA_LENS_FACING, &e) == ACAMERA_OK &&
            e.count && e.data.u8[0] == ACAMERA_LENS_FACING_FRONT) {
            id = ids->cameraIds[i];
            if (ACameraMetadata_getConstEntry(chars, ACAMERA_SENSOR_ORIENTATION, &e) ==
                        ACAMERA_OK &&
                e.count)
                mOrientation = e.data.i32[0];
        }
        ACameraMetadata_free(chars);
    }
    ACameraManager_deleteCameraIdList(ids);
    if (id.empty()) {
        fail("no front camera", -1);
        return false;
    }

    mDeviceCb.context = this;
    mDeviceCb.onDisconnected = [](void* ctx, ACameraDevice*) {
        static_cast<Camera*>(ctx)->fail("disconnected", 0);
    };
    mDeviceCb.onError = [](void* ctx, ACameraDevice*, int error) {
        static_cast<Camera*>(ctx)->fail("device error", error);
    };
    camera_status_t st = ACameraManager_openCamera(mManager, id.c_str(), &mDeviceCb, &mDevice);
    if (st != ACAMERA_OK) {
        fail("open", st);
        return false;
    }

    media_status_t ms = AImageReader_new(kWidth, kHeight, AIMAGE_FORMAT_YUV_420_888, 3, &mReader);
    if (ms != AMEDIA_OK) {
        fail("image reader", ms);
        return false;
    }
    mListener.context = this;
    mListener.onImageAvailable = [](void* ctx, AImageReader* reader) {
        static_cast<Camera*>(ctx)->onImage(reader);
    };
    AImageReader_setImageListener(mReader, &mListener);
    ANativeWindow* window = nullptr;
    AImageReader_getWindow(mReader, &window);

    ACaptureSessionOutputContainer_create(&mOutputs);
    ACaptureSessionOutput_create(window, &mReaderOutput);
    ACaptureSessionOutputContainer_add(mOutputs, mReaderOutput);
    ACameraOutputTarget_create(window, &mReaderTarget);
    ACameraDevice_createCaptureRequest(mDevice, TEMPLATE_PREVIEW, &mRequest);
    if (!mRequest) {
        fail("request", -1);
        return false;
    }
    ACaptureRequest_addTarget(mRequest, mReaderTarget);
    if (preview) {
        ACaptureSessionOutput_create(preview, &mPreviewOutput);
        ACaptureSessionOutputContainer_add(mOutputs, mPreviewOutput);
        ACameraOutputTarget_create(preview, &mPreviewTarget);
        ACaptureRequest_addTarget(mRequest, mPreviewTarget);
    }

    mSessionCb.context = this;
    mSessionCb.onClosed = [](void*, ACameraCaptureSession*) {};
    mSessionCb.onReady = [](void*, ACameraCaptureSession*) {};
    mSessionCb.onActive = [](void*, ACameraCaptureSession*) {};
    st = ACameraDevice_createCaptureSession(mDevice, mOutputs, &mSessionCb, &mSession);
    if (st != ACAMERA_OK) {
        fail("session", st);
        return false;
    }
    st = ACameraCaptureSession_setRepeatingRequest(mSession, nullptr, 1, &mRequest, nullptr);
    if (st != ACAMERA_OK) {
        fail("repeating request", st);
        return false;
    }
    ALOGI("camera %s streaming (sensor orientation %d%s)", id.c_str(), mOrientation,
          preview ? ", preview" : "");
    return true;
}

void Camera::stop() {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mFn = nullptr;
    }
    if (mSession) {
        ACameraCaptureSession_stopRepeating(mSession);
        ACameraCaptureSession_close(mSession);
        mSession = nullptr;
    }
    if (mRequest) ACaptureRequest_free(mRequest);
    if (mReaderTarget) ACameraOutputTarget_free(mReaderTarget);
    if (mPreviewTarget) ACameraOutputTarget_free(mPreviewTarget);
    if (mOutputs) ACaptureSessionOutputContainer_free(mOutputs);
    if (mReaderOutput) ACaptureSessionOutput_free(mReaderOutput);
    if (mPreviewOutput) ACaptureSessionOutput_free(mPreviewOutput);
    mRequest = nullptr;
    mReaderTarget = mPreviewTarget = nullptr;
    mOutputs = nullptr;
    mReaderOutput = mPreviewOutput = nullptr;
    if (mDevice) {
        ACameraDevice_close(mDevice);
        mDevice = nullptr;
    }
    if (mReader) {
        AImageReader_delete(mReader);
        mReader = nullptr;
    }
    if (mManager) {
        ACameraManager_delete(mManager);
        mManager = nullptr;
    }
}

/* YUV 4:2:0 -> RGB888 (BT.601 full range), turned upright by the sensor orientation */
void Camera::onImage(AImageReader* reader) {
    AImage* image = nullptr;
    if (AImageReader_acquireLatestImage(reader, &image) != AMEDIA_OK || !image) return;

    std::lock_guard<std::mutex> lock(mLock);
    int32_t w = 0, h = 0, yStride = 0, uvStride = 0, uvPixel = 0;
    uint8_t *py = nullptr, *pu = nullptr, *pv = nullptr;
    int ly = 0, lu = 0, lv = 0;
    AImage_getWidth(image, &w);
    AImage_getHeight(image, &h);
    AImage_getPlaneRowStride(image, 0, &yStride);
    AImage_getPlaneRowStride(image, 1, &uvStride);
    AImage_getPlanePixelStride(image, 1, &uvPixel);
    AImage_getPlaneData(image, 0, &py, &ly);
    AImage_getPlaneData(image, 1, &pu, &lu);
    AImage_getPlaneData(image, 2, &pv, &lv);
    if (mFn && py && pu && pv && w > 0 && h > 0) {
        const int rot = ((mOrientation % 360) + 360) % 360;
        const bool swap = rot == 90 || rot == 270;
        const int ow = swap ? h : w, oh = swap ? w : h;
        mRgb.resize(size_t(ow) * oh * 3);
        for (int y = 0; y < h; y++) {
            const uint8_t* yr = py + size_t(y) * yStride;
            const uint8_t* ur = pu + size_t(y / 2) * uvStride;
            const uint8_t* vr = pv + size_t(y / 2) * uvStride;
            for (int x = 0; x < w; x++) {
                int Y = yr[x];
                int U = ur[size_t(x / 2) * uvPixel] - 128, V = vr[size_t(x / 2) * uvPixel] - 128;
                /*
                 * A front camera's sensor orientation is how far the picture
                 * has to be turned clockwise to be upright; no mirroring
                 * (enrolment and unlock see the same).
                 */
                int ox, oy;
                switch (rot) {
                    case 90:  ox = h - 1 - y; oy = x; break;
                    case 180: ox = w - 1 - x; oy = h - 1 - y; break;
                    case 270: ox = y; oy = w - 1 - x; break;
                    default:  ox = x; oy = y; break;
                }
                uint8_t* o = &mRgb[(size_t(oy) * ow + ox) * 3];
                o[0] = clip(Y + ((359 * V) >> 8));
                o[1] = clip(Y - ((88 * U + 183 * V) >> 8));
                o[2] = clip(Y + ((454 * U) >> 8));
            }
        }
        mFn(mRgb.data(), ow, oh);
    }
    AImage_delete(image);
}

}  // namespace cezanne::face
