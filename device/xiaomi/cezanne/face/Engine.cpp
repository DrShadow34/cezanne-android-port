#define LOG_TAG "cezanne-face"

#include "Engine.h"

#include <log/log.h>
#include <onnxruntime_c_api.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace cezanne::face {

namespace {

constexpr int kDetectSize = 640;    /* the model's fixed input */
constexpr int kFaceSize = 112;
constexpr float kNmsIou = 0.3f;

/* SFace's aligned landmark positions in its 112 x 112 input (OpenCV FaceRecognizerSF) */
constexpr float kTemplate[10] = {38.2946f, 51.6963f, 73.5318f, 51.5014f, 56.0252f,
                                 71.7366f, 41.5493f, 92.3655f, 70.7299f, 92.2041f};

inline float clamp01(float v) {
    return std::min(1.0f, std::max(0.0f, v));
}

float iou(const Box& a, const Box& b) {
    float x1 = std::max(a.x, b.x), y1 = std::max(a.y, b.y);
    float x2 = std::min(a.x + a.w, b.x + b.w), y2 = std::min(a.y + a.h, b.y + b.h);
    float inter = std::max(0.0f, x2 - x1) * std::max(0.0f, y2 - y1);
    float uni = a.w * a.h + b.w * b.h - inter;
    return uni > 0 ? inter / uni : 0;
}

/* bilinear sample of one channel, edges clamped */
inline float sample(const uint8_t* rgb, int w, int h, float x, float y, int c) {
    x = std::min(std::max(x, 0.0f), float(w - 1));
    y = std::min(std::max(y, 0.0f), float(h - 1));
    int x0 = int(x), y0 = int(y);
    int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    float fx = x - x0, fy = y - y0;
    const uint8_t* p00 = rgb + (size_t(y0) * w + x0) * 3 + c;
    const uint8_t* p01 = rgb + (size_t(y0) * w + x1) * 3 + c;
    const uint8_t* p10 = rgb + (size_t(y1) * w + x0) * 3 + c;
    const uint8_t* p11 = rgb + (size_t(y1) * w + x1) * 3 + c;
    return (*p00 * (1 - fx) + *p01 * fx) * (1 - fy) + (*p10 * (1 - fx) + *p11 * fx) * fy;
}

}  // namespace

Engine::~Engine() {
    if (!mApi) return;
    if (mDetect) mApi->ReleaseSession(mDetect);
    if (mRecognise) mApi->ReleaseSession(mRecognise);
    for (OrtSession* s : mLive)
        if (s) mApi->ReleaseSession(s);
    if (mMem) mApi->ReleaseMemoryInfo(mMem);
    if (mEnv) mApi->ReleaseEnv(mEnv);
}

bool Engine::ok(void* status, const char* what) {
    OrtStatus* s = static_cast<OrtStatus*>(status);
    if (!s) return true;
    ALOGE("%s: %s", what, mApi->GetErrorMessage(s));
    mApi->ReleaseStatus(s);
    return false;
}

OrtSession* Engine::open(const std::string& path) {
    OrtSessionOptions* opts = nullptr;
    if (!ok(mApi->CreateSessionOptions(&opts), "session options")) return nullptr;
    ok(mApi->SetIntraOpNumThreads(opts, mThreads), "threads");
    ok(mApi->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL), "optimisation");
    OrtSession* s = nullptr;
    bool good = ok(mApi->CreateSession(mEnv, path.c_str(), opts, &s), path.c_str());
    mApi->ReleaseSessionOptions(opts);
    return good ? s : nullptr;
}

bool Engine::init(const std::string& dir, bool recognise, int threads) {
    mThreads = threads;
    mApi = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!mApi) {
        ALOGE("ONNX Runtime: no API version %d", ORT_API_VERSION);
        return false;
    }
    if (!ok(mApi->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "cezanne-face", &mEnv), "env")) return false;
    if (!ok(mApi->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mMem), "memory info"))
        return false;
    mDetect = open(dir + "/face_detection_yunet.onnx");
    if (recognise) mRecognise = open(dir + "/face_recognition_sface.onnx");
    if (recognise) {
        mLive[0] = open(dir + "/face_liveness_v2.onnx");
        mLive[1] = open(dir + "/face_liveness_v1se.onnx");
    }
    if (!mDetect || (recognise && (!mRecognise || !mLive[0] || !mLive[1]))) return false;

    OrtAllocator* alloc = nullptr;
    if (!ok(mApi->GetAllocatorWithDefaultOptions(&alloc), "allocator")) return false;
    auto name = [&](OrtSession* s, bool input, size_t i) {
        char* n = nullptr;
        std::string out;
        OrtStatus* st = input ? mApi->SessionGetInputName(s, i, alloc, &n)
                              : mApi->SessionGetOutputName(s, i, alloc, &n);
        if (ok(st, "name") && n) {
            out = n;
            alloc->Free(alloc, n);
        }
        return out;
    };
    size_t count = 0;
    mDetectIn = name(mDetect, true, 0);
    if (!ok(mApi->SessionGetOutputCount(mDetect, &count), "output count")) return false;
    for (size_t i = 0; i < count; i++) mDetectOut.push_back(name(mDetect, false, i));
    if (recognise) {
        mRecogniseIn = name(mRecognise, true, 0);
        mRecogniseOut = name(mRecognise, false, 0);
        for (int i = 0; i < 2; i++) {
            mLiveIn[i] = name(mLive[i], true, 0);
            mLiveOut[i] = name(mLive[i], false, 0);
            if (mLiveIn[i].empty() || mLiveOut[i].empty()) return false;
        }
    }
    ALOGI("models loaded (%zu detector outputs)", mDetectOut.size());
    return !mDetectIn.empty() && count >= 12 &&
           (!recognise || (!mRecogniseIn.empty() && !mRecogniseOut.empty()));
}

std::vector<Box> Engine::detect(const uint8_t* rgb, int w, int h) {
    std::vector<Box> faces;
    if (!mDetect || w <= 0 || h <= 0) return faces;

    /* letterbox into the 640 x 640 input: BGR planes, 0..255, the rest black */
    const float scale = float(kDetectSize) / std::max(w, h);
    const int sw = std::min(kDetectSize, int(std::lround(w * scale)));
    const int sh = std::min(kDetectSize, int(std::lround(h * scale)));
    const size_t plane = size_t(kDetectSize) * kDetectSize;
    mDetectBuf.assign(3 * plane, 0.0f);
    for (int y = 0; y < sh; y++) {
        for (int x = 0; x < sw; x++) {
            float fx = (x + 0.5f) / scale - 0.5f, fy = (y + 0.5f) / scale - 0.5f;
            size_t o = size_t(y) * kDetectSize + x;
            mDetectBuf[o] = sample(rgb, w, h, fx, fy, 2);
            mDetectBuf[plane + o] = sample(rgb, w, h, fx, fy, 1);
            mDetectBuf[2 * plane + o] = sample(rgb, w, h, fx, fy, 0);
        }
    }

    const int64_t shape[4] = {1, 3, kDetectSize, kDetectSize};
    OrtValue* in = nullptr;
    if (!ok(mApi->CreateTensorWithDataAsOrtValue(mMem, mDetectBuf.data(),
                                                 mDetectBuf.size() * sizeof(float), shape, 4,
                                                 ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in),
            "detector input"))
        return faces;
    std::vector<const char*> outNames;
    for (const auto& n : mDetectOut) outNames.push_back(n.c_str());
    std::vector<OrtValue*> out(outNames.size(), nullptr);
    const char* inName = mDetectIn.c_str();
    bool ran = ok(mApi->Run(mDetect, nullptr, &inName, &in, 1, outNames.data(), outNames.size(),
                            out.data()),
                  "detector");
    mApi->ReleaseValue(in);
    if (!ran) return faces;

    auto tensor = [&](const std::string& n) -> const float* {
        for (size_t i = 0; i < mDetectOut.size(); i++) {
            if (mDetectOut[i] != n) continue;
            float* p = nullptr;
            if (ok(mApi->GetTensorMutableData(out[i], reinterpret_cast<void**>(&p)), n.c_str()))
                return p;
        }
        return nullptr;
    };

    std::vector<Box> all;
    for (int stride : {8, 16, 32}) {
        const std::string s = std::to_string(stride);
        const float* cls = tensor("cls_" + s);
        const float* obj = tensor("obj_" + s);
        const float* bbox = tensor("bbox_" + s);
        const float* kps = tensor("kps_" + s);
        if (!cls || !obj || !bbox || !kps) continue;
        const int cols = kDetectSize / stride, rows = kDetectSize / stride;
        for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols; c++) {
                const size_t i = size_t(r) * cols + c;
                float score = std::sqrt(clamp01(cls[i]) * clamp01(obj[i]));
                if (score < kDetectScore) continue;
                Box b;
                float cx = (c + bbox[i * 4]) * stride, cy = (r + bbox[i * 4 + 1]) * stride;
                float bw = std::exp(bbox[i * 4 + 2]) * stride;
                float bh = std::exp(bbox[i * 4 + 3]) * stride;
                b.x = (cx - bw / 2) / scale;
                b.y = (cy - bh / 2) / scale;
                b.w = bw / scale;
                b.h = bh / scale;
                b.score = score;
                for (int k = 0; k < 5; k++) {
                    b.kps[2 * k] = (kps[i * 10 + 2 * k] + c) * stride / scale;
                    b.kps[2 * k + 1] = (kps[i * 10 + 2 * k + 1] + r) * stride / scale;
                }
                all.push_back(b);
            }
        }
    }
    for (OrtValue* v : out)
        if (v) mApi->ReleaseValue(v);

    std::sort(all.begin(), all.end(), [](const Box& a, const Box& b) { return a.score > b.score; });
    for (const Box& b : all) {
        bool keep = true;
        for (const Box& f : faces)
            if (iou(b, f) > kNmsIou) keep = false;
        if (keep) faces.push_back(b);
    }
    std::sort(faces.begin(), faces.end(),
              [](const Box& a, const Box& b) { return a.w * a.h > b.w * b.h; });
    return faces;
}

bool Engine::embed(const uint8_t* rgb, int w, int h, const Box& face, Embedding* out) {
    if (!mRecognise) return false;

    /*
     * Similarity transform (scale, rotation, shift; least squares over the
     * five landmarks) from the template to the picture: p = M t + T.
     */
    float mtx = 0, mty = 0, mpx = 0, mpy = 0;
    for (int k = 0; k < 5; k++) {
        mtx += kTemplate[2 * k] / 5;
        mty += kTemplate[2 * k + 1] / 5;
        mpx += face.kps[2 * k] / 5;
        mpy += face.kps[2 * k + 1] / 5;
    }
    float var = 0, a = 0, b = 0;
    for (int k = 0; k < 5; k++) {
        float tx = kTemplate[2 * k] - mtx, ty = kTemplate[2 * k + 1] - mty;
        float px = face.kps[2 * k] - mpx, py = face.kps[2 * k + 1] - mpy;
        var += tx * tx + ty * ty;
        a += tx * px + ty * py;
        b += tx * py - ty * px;
    }
    if (var <= 0) return false;
    a /= var;
    b /= var;
    const float scale = std::sqrt(a * a + b * b);
    if (scale < 0.2f) return false;     /* a face under ~25 pixels: no use */

    const size_t plane = size_t(kFaceSize) * kFaceSize;
    mRecogniseBuf.resize(3 * plane);
    for (int y = 0; y < kFaceSize; y++) {
        for (int x = 0; x < kFaceSize; x++) {
            float tx = x - mtx, ty = y - mty;
            float px = a * tx - b * ty + mpx, py = b * tx + a * ty + mpy;
            size_t o = size_t(y) * kFaceSize + x;
            for (int c = 0; c < 3; c++) mRecogniseBuf[c * plane + o] = sample(rgb, w, h, px, py, c);
        }
    }

    const int64_t shape[4] = {1, 3, kFaceSize, kFaceSize};
    OrtValue* in = nullptr;
    if (!ok(mApi->CreateTensorWithDataAsOrtValue(mMem, mRecogniseBuf.data(),
                                                 mRecogniseBuf.size() * sizeof(float), shape, 4,
                                                 ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in),
            "recogniser input"))
        return false;
    const char* inName = mRecogniseIn.c_str();
    const char* outName = mRecogniseOut.c_str();
    OrtValue* res = nullptr;
    bool ran = ok(mApi->Run(mRecognise, nullptr, &inName, &in, 1, &outName, 1, &res), "recogniser");
    mApi->ReleaseValue(in);
    if (!ran) return false;
    float* p = nullptr;
    bool good = ok(mApi->GetTensorMutableData(res, reinterpret_cast<void**>(&p)), "embedding");
    if (good) {
        float norm = 0;
        for (size_t i = 0; i < out->size(); i++) norm += p[i] * p[i];
        norm = std::sqrt(norm);
        good = norm > 0;
        for (size_t i = 0; good && i < out->size(); i++) (*out)[i] = p[i] / norm;
    }
    mApi->ReleaseValue(res);
    return good;
}

bool Engine::live(const uint8_t* rgb, int w, int h, const Box& face, float* score) {
    constexpr int kSize = 80;
    constexpr float kScales[2] = {2.7f, 4.0f};     /* v2, v1se */
    if (!mLive[0] || !mLive[1] || face.w < 1 || face.h < 1 || w < 2 || h < 2) return false;

    float sum[3] = {0, 0, 0};
    const size_t plane = size_t(kSize) * kSize;
    mLiveBuf.resize(3 * plane);
    for (int m = 0; m < 2; m++) {
        /* the box grown about its middle, as far as the picture allows, then moved inside */
        const float scale = std::min({(h - 1) / face.h, (w - 1) / face.w, kScales[m]});
        const float bw = face.w * scale, bh = face.h * scale;
        float x0 = face.x + face.w / 2 - bw / 2, y0 = face.y + face.h / 2 - bh / 2;
        x0 = std::min(std::max(x0, 0.0f), w - 1 - bw);
        y0 = std::min(std::max(y0, 0.0f), h - 1 - bh);
        /* BGR planes, 0..255 (the nets were trained on OpenCV pictures, not divided) */
        for (int y = 0; y < kSize; y++) {
            for (int x = 0; x < kSize; x++) {
                const float px = x0 + (x + 0.5f) * bw / kSize - 0.5f;
                const float py = y0 + (y + 0.5f) * bh / kSize - 0.5f;
                const size_t o = size_t(y) * kSize + x;
                for (int c = 0; c < 3; c++)
                    mLiveBuf[(2 - c) * plane + o] = sample(rgb, w, h, px, py, c);
            }
        }
        const int64_t shape[4] = {1, 3, kSize, kSize};
        OrtValue* in = nullptr;
        if (!ok(mApi->CreateTensorWithDataAsOrtValue(mMem, mLiveBuf.data(),
                                                     mLiveBuf.size() * sizeof(float), shape, 4,
                                                     ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in),
                "liveness input"))
            return false;
        const char* inName = mLiveIn[m].c_str();
        const char* outName = mLiveOut[m].c_str();
        OrtValue* res = nullptr;
        bool ran = ok(mApi->Run(mLive[m], nullptr, &inName, &in, 1, &outName, 1, &res), "liveness");
        mApi->ReleaseValue(in);
        if (!ran) return false;
        float* p = nullptr;
        bool good = ok(mApi->GetTensorMutableData(res, reinterpret_cast<void**>(&p)), "liveness output");
        if (good) {
            const float top = std::max({p[0], p[1], p[2]});
            float e[3], total = 0;
            for (int k = 0; k < 3; k++) total += e[k] = std::exp(p[k] - top);
            for (int k = 0; k < 3; k++) sum[k] += e[k] / total;
        }
        mApi->ReleaseValue(res);
        if (!good) return false;
    }
    *score = sum[1] / 2;
    return true;
}

float Engine::cosine(const Embedding& a, const Embedding& b) {
    float dot = 0;
    for (size_t i = 0; i < a.size(); i++) dot += a[i] * b[i];
    return dot;
}

}  // namespace cezanne::face
