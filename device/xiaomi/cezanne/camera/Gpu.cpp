#define LOG_TAG "cezanne.camera.gpu"

#include "Gpu.h"

#include <drm/drm_fourcc.h>
#include <log/log.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace cezanne::camera {

namespace {

const char* kVertex = R"(#version 300 es
out vec2 uv;
void main() {
    /* one triangle covering the viewport */
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

/*
 * Rows run the same way in source and target memory (row 0 first), so no
 * flip. Downscaling by more than about 2 (TAPS4): four bilinear taps spread
 * over the source footprint of the output pixel (a 4x4 box at 4:1) against
 * aliasing; up to there one tap, which at 2:1 (the chroma plane of a frame
 * at the source's size) sits between four texels and is their mean.
 * A program per plane (PLANE: 0 RGBA, 1 Y, 2 CbCr) and tap count, nothing
 * decided per pixel, the colours in mediump: the luma pass runs over every
 * pixel of a 3840x2160 frame 60 times a second, next to the ISP's own pass.
 */
const char* kFragment = R"(
precision mediump float;
uniform sampler2D tex;
uniform highp vec4 crop;      /* normalised x, y, w, h */
uniform highp vec2 texel;     /* 1 / source size */
uniform highp float spread;   /* source pixels per output pixel */
in highp vec2 uv;
out vec4 color;
void main() {
    highp vec2 p = crop.xy + uv * crop.zw;
#ifdef TAPS4
    highp vec2 d = texel * spread * 0.25;
    vec3 c = 0.25 * (texture(tex, p + vec2(-d.x, -d.y)).rgb +
                     texture(tex, p + vec2( d.x, -d.y)).rgb +
                     texture(tex, p + vec2(-d.x,  d.y)).rgb +
                     texture(tex, p + vec2( d.x,  d.y)).rgb);
#else
    vec3 c = texture(tex, p).rgb;
#endif
#if PLANE == 1
    color = vec4(dot(c, vec3(0.257, 0.504, 0.098)) + 0.0627, 0.0, 0.0, 1.0);
#elif PLANE == 2
    color = vec4(dot(c, vec3(-0.148, -0.291, 0.439)) + 0.502,
                 dot(c, vec3(0.439, -0.368, -0.071)) + 0.502, 0.0, 1.0);
#else
    color = vec4(c, 1.0);
#endif
}
)";

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        ALOGE("shader: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

}  // namespace

void Gpu::release() {
    if (mDisplay == EGL_NO_DISPLAY) return;
    if (mContext != EGL_NO_CONTEXT) {
        forgetAll();
        for (auto& planes : mPrograms)
            for (Program& pr : planes)
                if (pr.id) glDeleteProgram(pr.id);
        if (mVao) glDeleteVertexArrays(1, &mVao);
        eglMakeCurrent(mDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(mDisplay, mContext);
    }
    eglReleaseThread();
    for (auto& planes : mPrograms)
        for (Program& pr : planes) pr = Program();
    mVao = 0;
    mContext = EGL_NO_CONTEXT;
    mDisplay = EGL_NO_DISPLAY;
}

bool Gpu::init() {
    mDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (mDisplay == EGL_NO_DISPLAY || !eglInitialize(mDisplay, nullptr, nullptr)) {
        ALOGE("no EGL display");
        return false;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    /* EGL_KHR_no_config_context + EGL_KHR_surfaceless_context */
    mContext = eglCreateContext(mDisplay, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctxAttribs);
    if (mContext == EGL_NO_CONTEXT ||
        !eglMakeCurrent(mDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, mContext)) {
        ALOGE("EGL context: 0x%x", eglGetError());
        mContext = EGL_NO_CONTEXT;
        return false;
    }
    mCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
    mDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
    mImageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    /* EGL_ANDROID_native_fence_sync, where there */
    const char* ext = eglQueryString(mDisplay, EGL_EXTENSIONS);
    if (ext && strstr(ext, "EGL_ANDROID_native_fence_sync")) {
        mCreateSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
                eglGetProcAddress("eglCreateSyncKHR"));
        mDestroySync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
                eglGetProcAddress("eglDestroySyncKHR"));
        mDupFence = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
                eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    }
    if (!mCreateImage || !mDestroyImage || !mImageTargetTexture) {
        ALOGE("EGL image functions missing");
        return false;
    }

    for (int plane = 0; plane < 3; plane++)
        for (int taps4 = 0; taps4 < 2; taps4++) {
            Program& pr = mPrograms[plane][taps4];
            const std::string source = std::string("#version 300 es\n#define PLANE ") +
                                       std::to_string(plane) + (taps4 ? "\n#define TAPS4" : "") +
                                       kFragment;
            GLuint vs = compile(GL_VERTEX_SHADER, kVertex);
            GLuint fs = compile(GL_FRAGMENT_SHADER, source.c_str());
            if (!vs || !fs) return false;
            pr.id = glCreateProgram();
            glAttachShader(pr.id, vs);
            glAttachShader(pr.id, fs);
            glLinkProgram(pr.id);
            glDeleteShader(vs);
            glDeleteShader(fs);
            GLint linked = 0;
            glGetProgramiv(pr.id, GL_LINK_STATUS, &linked);
            if (!linked) {
                ALOGE("program link failed");
                return false;
            }
            pr.tex = glGetUniformLocation(pr.id, "tex");
            pr.crop = glGetUniformLocation(pr.id, "crop");
            pr.texel = glGetUniformLocation(pr.id, "texel");
            pr.spread = glGetUniformLocation(pr.id, "spread");
        }
    glGenVertexArrays(1, &mVao);
    ALOGI("GLES: %s, %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    return true;
}

GpuImage* Gpu::import(uintptr_t key, const DmabufDesc& d, bool renderTarget) {
    auto it = mImages.find(key);
    if (it != mImages.end()) {
        if (it->second->width == d.width && it->second->height == d.height &&
            (!renderTarget || it->second->fbo))
            return it->second.get();
        destroy(it->second.get());
        mImages.erase(it);
    }
    const EGLint attribs[] = {
            EGL_WIDTH, d.width,
            EGL_HEIGHT, d.height,
            EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(d.fourcc),
            EGL_DMA_BUF_PLANE0_FD_EXT, d.fd,
            EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(d.offset),
            EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(d.stride),
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
            EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
            EGL_NONE,
    };
    auto img = std::make_unique<GpuImage>();
    img->width = d.width;
    img->height = d.height;
    img->image = mCreateImage(mDisplay, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
    if (img->image == EGL_NO_IMAGE_KHR) {
        ALOGE("dma-buf import %dx%d stride %u fourcc %.4s: 0x%x", d.width, d.height, d.stride,
              reinterpret_cast<const char*>(&d.fourcc), eglGetError());
        return nullptr;
    }
    glGenTextures(1, &img->tex);
    glBindTexture(GL_TEXTURE_2D, img->tex);
    mImageTargetTexture(GL_TEXTURE_2D, img->image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (renderTarget) {
        glGenFramebuffers(1, &img->fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, img->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, img->tex, 0);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (st != GL_FRAMEBUFFER_COMPLETE) {
            ALOGE("render target %dx%d incomplete: 0x%x", d.width, d.height, st);
            destroy(img.get());
            return nullptr;
        }
    }
    GpuImage* ret = img.get();
    mImages[key] = std::move(img);
    return ret;
}

void Gpu::destroy(GpuImage* img) {
    if (img->fbo) glDeleteFramebuffers(1, &img->fbo);
    if (img->tex) glDeleteTextures(1, &img->tex);
    if (img->image != EGL_NO_IMAGE_KHR) mDestroyImage(mDisplay, img->image);
    img->fbo = img->tex = 0;
    img->image = EGL_NO_IMAGE_KHR;
}

void Gpu::forget(uintptr_t key) {
    auto it = mImages.find(key);
    if (it == mImages.end()) return;
    destroy(it->second.get());
    mImages.erase(it);
}

void Gpu::forgetAll() {
    for (auto& [key, img] : mImages) destroy(img.get());
    mImages.clear();
}

bool Gpu::draw(GpuImage* src, const float crop[4], GpuImage* dst, int plane) {
    if (!src || !dst || !dst->fbo) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, dst->fbo);
    glViewport(0, 0, dst->width, dst->height);
    /* every pixel is drawn: nothing of the old content to load into the tiles */
    const GLenum attachment = GL_COLOR_ATTACHMENT0;
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &attachment);
    const float spread = std::max(crop[2] / dst->width, crop[3] / dst->height);
    const Program& pr = mPrograms[plane][spread > 2.2f];
    glUseProgram(pr.id);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src->tex);
    glUniform1i(pr.tex, 0);
    glUniform4f(pr.crop, crop[0] / src->width, crop[1] / src->height, crop[2] / src->width,
                crop[3] / src->height);
    glUniform2f(pr.texel, 1.0f / src->width, 1.0f / src->height);
    glUniform1f(pr.spread, spread);
    glBindVertexArray(mVao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        ALOGE("blit: GL error 0x%x", err);
        return false;
    }
    return true;
}

void Gpu::finish() {
    glFinish();
}

int Gpu::fence() {
    if (!mCreateSync || !mDestroySync || !mDupFence) return -1;
    EGLSyncKHR sync = mCreateSync(mDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    if (sync == EGL_NO_SYNC_KHR) return -1;
    /* the fence exists once the commands are flushed */
    glFlush();
    const int fd = mDupFence(mDisplay, sync);
    mDestroySync(mDisplay, sync);
    return fd;
}

}  // namespace cezanne::camera
