#define LOG_TAG "cezanne.camera.faces"

#include "Faces.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include <log/log.h>

#include "Engine.h"

namespace cezanne::camera {

namespace {

constexpr const char* kModelDir = "/vendor/etc/cezanne-face";
constexpr int kLongSide = 480;                  /* of the copy the detector gets */
constexpr int64_t kIntervalNs = 200000000;      /* between two frames looked at */
constexpr int64_t kStaleNs = 1500000000;        /* faces older than this are gone */
constexpr int kMissesToTurn = 2;

int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

}  // namespace

Faces::Faces() = default;

Faces::~Faces() {
    {
        std::lock_guard<std::mutex> l(mLock);
        mRun = false;
    }
    mCv.notify_all();
    if (mThread.joinable()) mThread.join();
}

bool Faces::due() {
    std::lock_guard<std::mutex> l(mLock);
    return !mFailed && !mPending && !mBusy && steadyNs() - mSubmitNs >= kIntervalNs;
}

void Faces::submit(const uint8_t* rgba, int stride, int width, int height, const int field[4]) {
    if (width <= 0 || height <= 0) return;
    std::lock_guard<std::mutex> l(mLock);
    if (mFailed || mPending || mBusy) return;
    const int step = std::max(1, std::max(width, height) / kLongSide);
    mW = width / step;
    mH = height / step;
    mImage.resize(size_t(mW) * mH * 3);
    uint8_t* out = mImage.data();
    /* the middle sample of each step x step block: the ISP's output is smooth enough */
    for (int y = 0; y < mH; y++) {
        const uint8_t* row = rgba + size_t(y * step + step / 2) * stride + size_t(step / 2) * 4;
        for (int x = 0; x < mW; x++, row += size_t(step) * 4, out += 3) {
            out[0] = row[0];
            out[1] = row[1];
            out[2] = row[2];
        }
    }
    /* what the copy shows of the active array (the frame's edge beyond the last block is cut) */
    mField[0] = field[0];
    mField[1] = field[1];
    mField[2] = int(int64_t(field[2]) * (mW * step) / width);
    mField[3] = int(int64_t(field[3]) * (mH * step) / height);
    mSubmitNs = steadyNs();
    mPending = true;
    if (!mRun) {
        mRun = true;
        mThread = std::thread([this] { loop(); });
    }
    mCv.notify_all();
}

std::vector<Faces::Face> Faces::latest() {
    std::lock_guard<std::mutex> l(mLock);
    if (steadyNs() - mFacesNs > kStaleNs) mFaces.clear();
    return mFaces;
}

void Faces::reset() {
    std::lock_guard<std::mutex> l(mLock);
    mFaces.clear();
    mFacesNs = 0;
}

void Faces::loop() {
    std::vector<uint8_t> image, turned;
    std::unique_lock<std::mutex> l(mLock);
    while (mRun) {
        if (!mPending) {
            mCv.wait(l);
            continue;
        }
        mPending = false;
        mBusy = true;
        image.swap(mImage);
        const int w = mW, h = mH, angle = mAngle;
        int field[4];
        std::copy(mField, mField + 4, field);
        l.unlock();

        if (!mEngine) {
            auto engine = std::make_unique<face::Engine>();
            if (!engine->init(kModelDir, false, 2)) {
                ALOGE("no face detector");
                l.lock();
                mFailed = true;
                mBusy = false;
                continue;
            }
            mEngine = std::move(engine);
        }

        /* the frame turned clockwise by angle: tw x th */
        const bool swap = angle == 90 || angle == 270;
        const int tw = swap ? h : w, th = swap ? w : h;
        const uint8_t* src = image.data();
        if (angle) {
            turned.resize(image.size());
            for (int y = 0; y < th; y++) {
                uint8_t* o = turned.data() + size_t(y) * tw * 3;
                for (int x = 0; x < tw; x++, o += 3) {
                    int sx, sy;
                    if (angle == 90) {
                        sx = y;
                        sy = h - 1 - x;
                    } else if (angle == 180) {
                        sx = w - 1 - x;
                        sy = h - 1 - y;
                    } else {
                        sx = w - 1 - y;
                        sy = x;
                    }
                    const uint8_t* p = image.data() + (size_t(sy) * w + sx) * 3;
                    o[0] = p[0];
                    o[1] = p[1];
                    o[2] = p[2];
                }
            }
            src = turned.data();
        }
        const std::vector<face::Box> boxes = mEngine->detect(src, tw, th);

        std::vector<Face> faces;
        for (const face::Box& b : boxes) {
            if (int(faces.size()) >= kMaxFaces) break;
            /* the box's corners back in the frame as it came */
            const float cx[2] = {b.x, b.x + b.w}, cy[2] = {b.y, b.y + b.h};
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (int i = 0; i < 2; i++) {
                float fx, fy;
                if (angle == 90) {
                    fx = cy[i];
                    fy = h - cx[i];
                } else if (angle == 180) {
                    fx = w - cx[i];
                    fy = h - cy[i];
                } else if (angle == 270) {
                    fx = w - cy[i];
                    fy = cx[i];
                } else {
                    fx = cx[i];
                    fy = cy[i];
                }
                x0 = std::min(x0, fx);
                x1 = std::max(x1, fx);
                y0 = std::min(y0, fy);
                y1 = std::max(y1, fy);
            }
            x0 = std::clamp(x0, 0.0f, float(w));
            x1 = std::clamp(x1, 0.0f, float(w));
            y0 = std::clamp(y0, 0.0f, float(h));
            y1 = std::clamp(y1, 0.0f, float(h));
            if (x1 - x0 < 2 || y1 - y0 < 2) continue;
            Face f;
            f.rect[0] = field[0] + int(std::lround(x0 * field[2] / w));
            f.rect[1] = field[1] + int(std::lround(y0 * field[3] / h));
            f.rect[2] = field[0] + int(std::lround(x1 * field[2] / w));
            f.rect[3] = field[1] + int(std::lround(y1 * field[3] / h));
            f.score = uint8_t(std::clamp(int(std::lround(b.score * 100)), 1, 100));
            faces.push_back(f);
        }

        l.lock();
        mImage.swap(image);     /* its memory, for the next copy */
        mBusy = false;
        if (!faces.empty()) {
            if (mFaces.empty())
                ALOGI("%zu face(s), frame turned by %d degrees", faces.size(), angle);
            mMisses = 0;
        } else if (++mMisses >= kMissesToTurn) {
            mMisses = 0;
            mAngle = (mAngle + 90) % 360;
        }
        mFaces = std::move(faces);
        mFacesNs = steadyNs();
    }
}

}  // namespace cezanne::camera
