/*
 * Face detection (YuNet), recognition (SFace) and a liveness test
 * (MiniFASNet: print / screen against a real face) on ONNX Runtime, CPU.
 * Pictures are upright RGB888, rows top down, no padding.
 */
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

struct OrtApi;
struct OrtEnv;
struct OrtSession;
struct OrtMemoryInfo;

namespace cezanne::face {

struct Box {
    float x, y, w, h;   /* pixels of the picture given to detect() */
    float score;
    float kps[10];      /* right eye, left eye, nose, mouth right, mouth left: x, y */
};

using Embedding = std::array<float, 128>;   /* L2-normalised */

class Engine {
  public:
    ~Engine();
    /*
     * dir holds face_detection_yunet.onnx, face_recognition_sface.onnx and
     * face_liveness_v2.onnx / face_liveness_v1se.onnx;
     * without recognise only the detector is loaded (the camera HAL's face
     * rectangles), threads are ONNX Runtime's for one inference
     */
    bool init(const std::string& dir, bool recognise = true, int threads = 4);
    /* faces above the score threshold, the largest first */
    std::vector<Box> detect(const uint8_t* rgb, int w, int h);
    bool embed(const uint8_t* rgb, int w, int h, const Box& face, Embedding* out);

    /*
     * The face a real one in front of the camera, not a print or a screen:
     * Silent-Face-Anti-Spoofing's two MiniFASNets (the picture around the
     * face at 2.7 and 4 times its box, 80 x 80 each), their softmax summed;
     * *score is the "real" class's share, 0..1. False if it could not run.
     */
    bool live(const uint8_t* rgb, int w, int h, const Box& face, float* score);

    static float cosine(const Embedding& a, const Embedding& b);

    static constexpr float kDetectScore = 0.8f;
    /* OpenCV's threshold for SFace is 0.363 (LFW); stricter here: a lock screen */
    static constexpr float kMatch = 0.45f;
    /*
     * The "real" share of the two nets (upstream takes the largest class).
     * Measured on this camera, 480 pixels wide: a real face 200 pixels wide
     * or more has a median of 0.98 (a tenth of the frames below 0.8), a
     * photo on a TV stays below 0.3 there; with the face at 150..200 pixels
     * the real one drops to 0.77 and the photo reaches 0.6 (0.71 in an
     * unlock that passed at the first threshold, 0.6). So the test only
     * counts for a face of kLiveFace of the picture's width.
     */
    static constexpr float kLive = 0.85f;
    static constexpr float kLiveFace = 0.40f;

  private:
    OrtSession* open(const std::string& path);
    bool ok(void* status, const char* what);

    int mThreads = 4;
    const OrtApi* mApi = nullptr;
    OrtEnv* mEnv = nullptr;
    OrtMemoryInfo* mMem = nullptr;
    OrtSession* mDetect = nullptr;
    OrtSession* mRecognise = nullptr;
    OrtSession* mLive[2] = {nullptr, nullptr};
    std::string mLiveIn[2], mLiveOut[2];
    std::vector<float> mLiveBuf;
    std::string mDetectIn, mRecogniseIn, mRecogniseOut;
    std::vector<std::string> mDetectOut;
    std::vector<float> mDetectBuf, mRecogniseBuf;
};

}  // namespace cezanne::face
