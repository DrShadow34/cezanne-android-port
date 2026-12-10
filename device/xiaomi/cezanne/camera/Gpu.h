/*
 * GPU scaler: the ISP's RGBA frame (a dma-buf) cropped and scaled into RGBA
 * or NV12 dma-bufs (gralloc buffers from minigbm, or our own scratch buffers) with
 * GLES 3 through Android's EGL (Mesa panfrost). One context, used from one
 * thread (the session's result thread).
 */
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <cstdint>
#include <map>
#include <memory>

namespace cezanne::camera {

struct GpuImage {
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint tex = 0;
    GLuint fbo = 0;
    int width = 0, height = 0;
};

/* one RGBA dma-buf plane */
struct DmabufDesc {
    int fd;
    uint32_t offset, stride;
    int width, height;
    uint32_t fourcc;        /* DRM_FORMAT_ABGR8888 / XBGR8888 */
};

class Gpu {
  public:
    ~Gpu() { release(); }
    bool init();
    /* on the thread that called init() */
    void release();
    /* cached by key (the caller's handle / buffer identity) */
    GpuImage* import(uintptr_t key, const DmabufDesc& d, bool renderTarget);
    void forget(uintptr_t key);
    void forgetAll();
    /* src crop in source pixels (x, y, w, h) scaled onto the whole of dst */
    bool blit(GpuImage* src, const float crop[4], GpuImage* dst) {
        return draw(src, crop, dst, 0);
    }
    /*
     * The same into an NV12 buffer's two planes (imported as R8 and GR88,
     * the second half the size): BT.601 limited range, as libyuv's
     * ABGRToNV12 gave it.
     */
    bool blitNv12(GpuImage* src, const float crop[4], GpuImage* y, GpuImage* uv) {
        return draw(src, crop, y, 1) && draw(src, crop, uv, 2);
    }
    void finish();
    /*
     * What was drawn is on its way to the GPU: a sync file that signals
     * when it is through, or -1 where the context gives none (finish()
     * then). For the caller who has nothing to do with the pixels itself.
     */
    int fence();
    bool ok() const { return mContext != EGL_NO_CONTEXT; }

  private:
    void destroy(GpuImage* img);
    bool draw(GpuImage* src, const float crop[4], GpuImage* dst, int plane);

    EGLDisplay mDisplay = EGL_NO_DISPLAY;
    EGLContext mContext = EGL_NO_CONTEXT;
    /* by plane (RGBA, Y, CbCr) and one / four taps */
    struct Program {
        GLuint id = 0;
        GLint crop = -1, texel = -1, spread = -1, tex = -1;
    };
    Program mPrograms[3][2];
    GLuint mVao = 0;
    PFNEGLCREATEIMAGEKHRPROC mCreateImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC mDestroyImage = nullptr;
    PFNEGLCREATESYNCKHRPROC mCreateSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC mDestroySync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC mDupFence = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC mImageTargetTexture = nullptr;
    std::map<uintptr_t, std::unique_ptr<GpuImage>> mImages;
};

}  // namespace cezanne::camera
