/*
 * Face rectangles for the results (STATISTICS_FACE_DETECT_MODE SIMPLE):
 * YuNet, face unlock's detector (../face/Engine), on its own thread over a
 * small copy of a frame now and then. The frames are the sensor's, turned
 * by the sensor's orientation and the way the phone is held, and the
 * detector wants faces upright: it looks at the frame turned by the angle
 * that had a face last, and tries the next angle when there is none.
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace cezanne::face {
class Engine;
}

namespace cezanne::camera {

class Faces {
  public:
    struct Face {
        int32_t rect[4];    /* left, top, right, bottom: active array pixels */
        uint8_t score;      /* 1..100 */
    };
    static constexpr int kMaxFaces = 10;

    Faces();
    ~Faces();
    /* whether the detector would take a frame now (idle, and its interval is over) */
    bool due();
    /*
     * A frame for the detector: rgba is an ISP buffer (R, G, B, A bytes),
     * field (x, y, w, h) the part of the active array it shows. Copied
     * small before it returns.
     */
    void submit(const uint8_t* rgba, int stride, int width, int height, const int field[4]);
    /* the faces of the frame looked at last; none once that was long ago */
    std::vector<Face> latest();
    /* forgets the faces: a new stream */
    void reset();

  private:
    void loop();

    std::mutex mLock;
    std::condition_variable mCv;
    std::thread mThread;
    bool mRun = false;
    bool mPending = false, mBusy = false;
    bool mFailed = false;               /* the model did not load */
    int64_t mSubmitNs = 0;              /* steady clock */
    std::vector<uint8_t> mImage;        /* RGB888, mW x mH */
    int mW = 0, mH = 0;
    int mField[4] = {};
    std::vector<Face> mFaces;
    int64_t mFacesNs = 0;
    int mAngle = 0;                     /* degrees clockwise the frame is turned by */
    int mMisses = 0;
    std::unique_ptr<face::Engine> mEngine;
};

}  // namespace cezanne::camera
