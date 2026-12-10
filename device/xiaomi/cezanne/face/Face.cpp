/*
 * android.hardware.biometrics.face for the Redmi K30 Ultra: the pop-up front
 * camera (through the camera service, so the pop-up daemon and the camera's
 * arbitration work as for any client) and Engine (YuNet + SFace on the CPU).
 *
 * One RGB camera, no depth, no liveness test: a CONVENIENCE sensor (lock
 * screen only, never keystore). The hardware auth token of an enrolment is
 * only checked against the challenge handed out before (no TEE in the path).
 *
 * Enrolment: the HAL owns the camera and draws into the surface Settings
 * hands over (Settings' config_face_enroll_hal_owns_camera); kSamples
 * embeddings of one face are kept as the template, in
 * /data/vendor_de/<user>/facedata/template (one face per user).
 */
#define LOG_TAG "cezanne-face"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/face/BnFace.h>
#include <aidl/android/hardware/biometrics/face/BnSession.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/native_window.h>
#include <android/native_window_aidl.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>

#include "Camera.h"
#include "Engine.h"

namespace cezanne::face {

using namespace aidl::android::hardware::biometrics::face;
namespace common = aidl::android::hardware::biometrics::common;
namespace keymaster = aidl::android::hardware::keymaster;
using ndk::ScopedAStatus;
using Clock = std::chrono::steady_clock;

constexpr int kSensorId = 1;    /* 0 is the fingerprint sensor */
constexpr int kFaceId = 1;
constexpr size_t kSamples = 5;
constexpr auto kSampleGap = std::chrono::milliseconds(500);
constexpr auto kEnrolTimeout = std::chrono::seconds(30);
constexpr auto kAuthTimeout = std::chrono::seconds(5);
/* a face seen but not matched this many times: rejected */
constexpr int kRejectFrames = 6;
constexpr int kLiveFrames = 3;      /* matching frames in a row that pass the liveness test */
constexpr int kFarFrames = 30;      /* matching frames too far away for it (~2 s): the attempt ends */
constexpr int kSpoofFrames = 8;     /* matching frames that fail it: the attempt fails */
constexpr int kLockoutFailures = 5;
constexpr auto kLockout = std::chrono::seconds(30);
constexpr char kModels[] = "/vendor/etc/cezanne-face";

/*
 * The engine: loaded for an operation (~0.25 s, while the camera starts) and
 * dropped kEngineIdle after the last one; kept loaded it was 118 MB of PSS
 * in a process that is idle nearly always.
 */
constexpr auto kEngineIdle = std::chrono::seconds(20);

class EngineUse {
  public:
    EngineUse() {
        std::lock_guard<std::mutex> g(sLock);
        sGeneration++;
        sUsers++;
        if (!sEngine) {
            auto* n = new Engine();
            if (n->init(kModels))
                sEngine = n;
            else
                delete n;
        }
        mEngine = sEngine;
    }
    ~EngineUse() {
        uint64_t generation;
        {
            std::lock_guard<std::mutex> g(sLock);
            sUsers--;
            generation = ++sGeneration;
        }
        std::thread([generation] {
            std::this_thread::sleep_for(kEngineIdle);
            std::lock_guard<std::mutex> g(sLock);
            if (sGeneration == generation && sUsers == 0 && sEngine) {
                delete sEngine;
                sEngine = nullptr;
                LOG(INFO) << "models unloaded";
            }
        }).detach();
    }
    Engine* get() const { return mEngine; }

  private:
    static inline std::mutex sLock;
    static inline Engine* sEngine = nullptr;
    static inline int sUsers = 0;
    static inline uint64_t sGeneration = 0;
    Engine* mEngine = nullptr;
};

class Cancel : public common::BnCancellationSignal {
  public:
    explicit Cancel(std::shared_ptr<std::atomic<bool>> flag) : mFlag(std::move(flag)) {}
    ScopedAStatus cancel() override {
        *mFlag = true;
        return ScopedAStatus::ok();
    }

  private:
    std::shared_ptr<std::atomic<bool>> mFlag;
};

class Session : public BnSession {
  public:
    Session(int userId, std::shared_ptr<ISessionCallback> cb) : mUserId(userId), mCb(std::move(cb)) {
        load();
    }
    ~Session() override { join(); }

    ScopedAStatus generateChallenge() override {
        std::random_device rd;
        std::mt19937_64 gen((uint64_t(rd()) << 32) ^ rd());
        mChallenge = int64_t(gen() >> 1) | 1;
        mCb->onChallengeGenerated(mChallenge);
        return ScopedAStatus::ok();
    }

    ScopedAStatus revokeChallenge(int64_t challenge) override {
        if (challenge == mChallenge) mChallenge = 0;
        mCb->onChallengeRevoked(challenge);
        return ScopedAStatus::ok();
    }

    ScopedAStatus getEnrollmentConfig(EnrollmentType, std::vector<EnrollmentStageConfig>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }

    ScopedAStatus enroll(const keymaster::HardwareAuthToken& hat, EnrollmentType,
                         const std::vector<Feature>&,
                         const std::optional<aidl::android::hardware::common::NativeHandle>&,
                         std::shared_ptr<common::ICancellationSignal>* out) override {
        return startEnroll(hat, nullptr, out);
    }

    ScopedAStatus enrollWithContext(const keymaster::HardwareAuthToken& hat, EnrollmentType,
                                    const std::vector<Feature>&,
                                    const std::optional<aidl::android::hardware::common::NativeHandle>&,
                                    const common::OperationContext&,
                                    std::shared_ptr<common::ICancellationSignal>* out) override {
        return startEnroll(hat, nullptr, out);
    }

    ScopedAStatus enrollWithOptions(const FaceEnrollOptions& options,
                                    std::shared_ptr<common::ICancellationSignal>* out) override {
        ANativeWindow* window = options.surfacePreview ? options.surfacePreview->get() : nullptr;
        return startEnroll(options.hardwareAuthToken, window, out);
    }

    ScopedAStatus authenticate(int64_t operationId,
                               std::shared_ptr<common::ICancellationSignal>* out) override {
        auto flag = begin(out);
        mWorker = std::thread([this, operationId, flag] { doAuthenticate(operationId, *flag); });
        return ScopedAStatus::ok();
    }

    ScopedAStatus authenticateWithContext(int64_t operationId, const common::OperationContext&,
                                          std::shared_ptr<common::ICancellationSignal>* out) override {
        return authenticate(operationId, out);
    }

    ScopedAStatus detectInteraction(std::shared_ptr<common::ICancellationSignal>* out) override {
        begin(out);
        mCb->onError(Error::UNABLE_TO_PROCESS, 0);
        return ScopedAStatus::ok();
    }

    ScopedAStatus detectInteractionWithContext(const common::OperationContext&,
                                               std::shared_ptr<common::ICancellationSignal>* out) override {
        return detectInteraction(out);
    }

    ScopedAStatus enumerateEnrollments() override {
        join();
        mCb->onEnrollmentsEnumerated(mTemplate.empty() ? std::vector<int32_t>{}
                                                       : std::vector<int32_t>{kFaceId});
        return ScopedAStatus::ok();
    }

    ScopedAStatus removeEnrollments(const std::vector<int32_t>& ids) override {
        join();
        mTemplate.clear();
        unlink(path().c_str());
        mCb->onEnrollmentsRemoved(ids);
        return ScopedAStatus::ok();
    }

    ScopedAStatus getFeatures() override {
        mCb->onFeaturesRetrieved({});
        return ScopedAStatus::ok();
    }

    ScopedAStatus setFeature(const keymaster::HardwareAuthToken&, Feature feature, bool) override {
        mCb->onFeatureSet(feature);
        return ScopedAStatus::ok();
    }

    /* not a strong sensor: no authenticator id */
    ScopedAStatus getAuthenticatorId() override {
        mCb->onAuthenticatorIdRetrieved(0);
        return ScopedAStatus::ok();
    }

    ScopedAStatus invalidateAuthenticatorId() override {
        mCb->onAuthenticatorIdInvalidated(0);
        return ScopedAStatus::ok();
    }

    ScopedAStatus resetLockout(const keymaster::HardwareAuthToken&) override {
        mFailures = 0;
        mLockedUntil = {};
        mCb->onLockoutCleared();
        return ScopedAStatus::ok();
    }

    ScopedAStatus close() override {
        join();
        mCb->onSessionClosed();
        return ScopedAStatus::ok();
    }

    ScopedAStatus onContextChanged(const common::OperationContext&) override {
        return ScopedAStatus::ok();
    }

  private:
    /* the latest frame from the camera thread, taken by the worker */
    struct Frames {
        std::mutex lock;
        std::condition_variable cond;
        std::vector<uint8_t> rgb;
        int w = 0, h = 0;
        bool fresh = false;

        void put(const uint8_t* p, int pw, int ph) {
            std::lock_guard<std::mutex> g(lock);
            rgb.assign(p, p + size_t(pw) * ph * 3);
            w = pw;
            h = ph;
            fresh = true;
            cond.notify_one();
        }
        bool take(std::vector<uint8_t>* out, int* ow, int* oh) {
            std::unique_lock<std::mutex> g(lock);
            if (!cond.wait_for(g, std::chrono::milliseconds(200), [this] { return fresh; }))
                return false;
            out->swap(rgb);
            *ow = w;
            *oh = h;
            fresh = false;
            return true;
        }
    };

    std::string path() const {
        return "/data/vendor_de/" + std::to_string(mUserId) + "/facedata/template";
    }

    void load() {
        std::string data;
        mTemplate.clear();
        if (!android::base::ReadFileToString(path(), &data)) return;
        const size_t one = sizeof(float) * std::tuple_size<Embedding>::value;
        if (data.empty() || data.size() % one) return;
        mTemplate.resize(data.size() / one);
        memcpy(mTemplate.data(), data.data(), data.size());
    }

    bool save() {
        std::string data(reinterpret_cast<const char*>(mTemplate.data()),
                         mTemplate.size() * sizeof(Embedding));
        return android::base::WriteStringToFile(data, path(), 0600, getuid(), getgid());
    }

    void join() {
        if (mWorker.joinable()) {
            if (mCancel) *mCancel = true;
            mWorker.join();
        }
    }

    std::shared_ptr<std::atomic<bool>> begin(std::shared_ptr<common::ICancellationSignal>* out) {
        join();
        mCancel = std::make_shared<std::atomic<bool>>(false);
        *out = ndk::SharedRefBase::make<Cancel>(mCancel);
        return mCancel;
    }

    ScopedAStatus startEnroll(const keymaster::HardwareAuthToken& hat, ANativeWindow* window,
                              std::shared_ptr<common::ICancellationSignal>* out) {
        auto flag = begin(out);
        const bool allowed = mChallenge != 0 && hat.challenge == mChallenge && !hat.mac.empty();
        if (window) ANativeWindow_acquire(window);
        mWorker = std::thread([this, allowed, window, flag] {
            if (allowed)
                doEnroll(window, *flag);
            else
                mCb->onError(Error::UNABLE_TO_PROCESS, 0);
            if (window) ANativeWindow_release(window);
        });
        return ScopedAStatus::ok();
    }

    void enrolFrame(AcquiredInfo info) {
        EnrollmentFrame f;
        f.stage = EnrollmentStage::ENROLLING_MOVEMENT_1;
        f.data.acquiredInfo = info;
        mCb->onEnrollmentFrame(f);
    }

    /* how the face sits in the picture; GOOD when it can be used */
    static AcquiredInfo placement(const Box& b, int w, int h) {
        const float cx = (b.x + b.w / 2) / w, cy = (b.y + b.h / 2) / h, size = b.w / w;
        if (size < 0.22f) return AcquiredInfo::TOO_FAR;
        if (size > 0.85f) return AcquiredInfo::TOO_CLOSE;
        if (cx < 0.25f) return AcquiredInfo::FACE_TOO_LEFT;
        if (cx > 0.75f) return AcquiredInfo::FACE_TOO_RIGHT;
        if (cy < 0.2f) return AcquiredInfo::FACE_TOO_HIGH;
        if (cy > 0.8f) return AcquiredInfo::FACE_TOO_LOW;
        return AcquiredInfo::GOOD;
    }

    void doEnroll(ANativeWindow* window, const std::atomic<bool>& cancel) {
        EngineUse use;
        Engine* e = use.get();
        Frames frames;
        Camera camera;
        if (!e || !camera.start(window, [&frames](const uint8_t* p, int w, int h) { frames.put(p, w, h); })) {
            mCb->onError(Error::HW_UNAVAILABLE, 0);
            return;
        }
        enrolFrame(AcquiredInfo::START);

        std::vector<Embedding> samples;
        std::vector<uint8_t> rgb;
        int w = 0, h = 0;
        bool first = true;
        auto last = Clock::time_point{};
        const auto deadline = Clock::now() + kEnrolTimeout;
        while (samples.size() < kSamples) {
            if (cancel) {
                mCb->onError(Error::CANCELED, 0);
                return;
            }
            if (camera.failed()) {
                mCb->onError(Error::HW_UNAVAILABLE, 0);
                return;
            }
            if (Clock::now() > deadline) {
                mCb->onError(Error::TIMEOUT, 0);
                return;
            }
            if (!frames.take(&rgb, &w, &h)) continue;
            if (first) {
                first = false;
                enrolFrame(AcquiredInfo::FIRST_FRAME_RECEIVED);
            }
            auto faces = e->detect(rgb.data(), w, h);
            if (faces.empty()) {
                enrolFrame(AcquiredInfo::NOT_DETECTED);
                continue;
            }
            AcquiredInfo info = placement(faces[0], w, h);
            if (info != AcquiredInfo::GOOD) {
                enrolFrame(info);
                continue;
            }
            if (Clock::now() - last < kSampleGap) continue;
            Embedding emb;
            if (!e->embed(rgb.data(), w, h, faces[0], &emb)) continue;
            /* one person: every sample close to the first */
            if (!samples.empty() && Engine::cosine(samples[0], emb) < Engine::kMatch) {
                enrolFrame(AcquiredInfo::TOO_DIFFERENT);
                continue;
            }
            samples.push_back(emb);
            last = Clock::now();
            enrolFrame(AcquiredInfo::GOOD);
            if (samples.size() < kSamples)
                mCb->onEnrollmentProgress(kFaceId, int(kSamples - samples.size()));
        }
        camera.stop();
        mTemplate = samples;
        if (!save()) {
            PLOG(ERROR) << path();
            mTemplate.clear();
            mCb->onError(Error::NO_SPACE, 0);
            return;
        }
        LOG(INFO) << "face enrolled for user " << mUserId;
        mCb->onEnrollmentProgress(kFaceId, 0);
    }

    void doAuthenticate(int64_t operationId, const std::atomic<bool>& cancel) {
        if (Clock::now() < mLockedUntil) {
            mCb->onLockoutTimed(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        mLockedUntil - Clock::now())
                                        .count());
            return;
        }
        EngineUse use;
        Engine* e = use.get();
        Frames frames;
        Camera camera;
        if (mTemplate.empty() || !e ||
            !camera.start(nullptr, [&frames](const uint8_t* p, int w, int h) { frames.put(p, w, h); })) {
            mCb->onError(Error::HW_UNAVAILABLE, 0);
            return;
        }

        std::vector<uint8_t> rgb;
        int w = 0, h = 0, rejected = 0, liveRun = 0, notLive = 0, far = 0;
        bool tooFar = false;
        float best = -1, bestLive = -1;
        const auto start = Clock::now();
        while (true) {
            if (cancel) {
                mCb->onError(Error::CANCELED, 0);
                return;
            }
            if (camera.failed()) {
                mCb->onError(Error::HW_UNAVAILABLE, 0);
                return;
            }
            if (Clock::now() - start > kAuthTimeout) {
                mCb->onError(Error::TIMEOUT, 0);
                return;
            }
            if (!frames.take(&rgb, &w, &h)) continue;
            auto faces = e->detect(rgb.data(), w, h);
            Embedding emb;
            if (faces.empty() || faces[0].w < 0.15f * w ||
                !e->embed(rgb.data(), w, h, faces[0], &emb))
                continue;
            float score = -1;
            for (const Embedding& t : mTemplate) score = std::max(score, Engine::cosine(t, emb));
            best = std::max(best, score);
            /*
             * The right face, and a real one: kLiveFrames matching frames in
             * a row that pass the liveness test (a print or a screen that
             * slips through once has to do it again at once); kSpoofFrames
             * matching frames that fail it end the attempt as a wrong face.
             */
            float liveScore = 0;
            if (score >= Engine::kMatch && faces[0].w < Engine::kLiveFace * w) {
                /*
                 * Too far for the liveness test to tell: neither for nor
                 * against, the lock screen says "move closer". Not for long:
                 * the attempt ends (not counted towards the lockout) instead
                 * of running into the timeout, after which the lock screen
                 * starts the next one and the pop-up stays out (11 s seen).
                 */
                liveRun = 0;
                if (far % 8 == 0) {
                    LOG(INFO) << "match " << score << ", face " << faces[0].w << " of " << w
                              << ": too small for the liveness test";
                    AuthenticationFrame f;
                    f.data.acquiredInfo = AcquiredInfo::TOO_FAR;
                    mCb->onAuthenticationFrame(f);
                }
                if (++far >= kFarFrames) {
                    tooFar = true;
                    break;
                }
                continue;
            }
            if (score >= Engine::kMatch) {
                const bool isLive = e->live(rgb.data(), w, h, faces[0], &liveScore) &&
                                    liveScore >= Engine::kLive;
                LOG(INFO) << "match " << score << ", face " << faces[0].w << ", live " << liveScore;
                bestLive = std::max(bestLive, liveScore);
                liveRun = isLive ? liveRun + 1 : 0;
                if (!isLive && ++notLive >= kSpoofFrames) break;
            }
            if (score >= Engine::kMatch && liveRun >= kLiveFrames) {
                camera.stop();
                LOG(INFO) << "face matched (" << score << ", live " << liveScore << ") after "
                          << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count()
                          << " ms";
                mFailures = 0;
                keymaster::HardwareAuthToken hat;
                hat.challenge = operationId;
                hat.userId = 0;
                hat.authenticatorId = 0;
                hat.authenticatorType = keymaster::HardwareAuthenticatorType::NONE;
                hat.timestamp.milliSeconds = 0;
                mCb->onAuthenticationSucceeded(kFaceId, hat);
                return;
            }
            if (score < Engine::kMatch && ++rejected >= kRejectFrames) break;
        }
        camera.stop();
        LOG(INFO) << "face not matched (best " << best << ", live " << bestLive << ", "
                  << notLive << " frames not live)";
        mCb->onAuthenticationFailed();
        if (tooFar) return;
        if (++mFailures >= kLockoutFailures) {
            mFailures = 0;
            mLockedUntil = Clock::now() + kLockout;
            mCb->onLockoutTimed(std::chrono::duration_cast<std::chrono::milliseconds>(kLockout).count());
        }
    }

    const int mUserId;
    std::shared_ptr<ISessionCallback> mCb;
    std::thread mWorker;
    std::shared_ptr<std::atomic<bool>> mCancel;
    int64_t mChallenge = 0;
    std::vector<Embedding> mTemplate;
    int mFailures = 0;
    Clock::time_point mLockedUntil{};
};

class Face : public BnFace {
  public:
    ScopedAStatus getSensorProps(std::vector<SensorProps>* out) override {
        SensorProps p;
        p.commonProps.sensorId = kSensorId;
        p.commonProps.sensorStrength = common::SensorStrength::CONVENIENCE;
        p.commonProps.maxEnrollmentsPerUser = 1;
        common::ComponentInfo info;
        info.componentId = "camera";
        info.hardwareVersion = "front";
        info.firmwareVersion = "";
        info.serialNumber = "";
        info.softwareVersion = "YuNet 2023mar / SFace 2021dec";
        p.commonProps.componentInfo = {info};
        p.sensorType = FaceSensorType::RGB;
        p.halControlsPreview = true;
        p.previewDisplayId = 0;
        p.enrollPreviewWidth = 1080;
        p.enrollPreviewHeight = 1080;
        p.enrollTranslationX = 0;
        p.enrollTranslationY = 0;
        p.enrollPreviewScale = 1.0f;
        p.supportsDetectInteraction = false;
        *out = {p};
        return ScopedAStatus::ok();
    }

    ScopedAStatus createSession(int32_t sensorId, int32_t userId,
                                const std::shared_ptr<ISessionCallback>& cb,
                                std::shared_ptr<ISession>* out) override {
        if (sensorId != kSensorId || !cb) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        *out = ndk::SharedRefBase::make<Session>(userId, cb);
        return ScopedAStatus::ok();
    }
};

}  // namespace cezanne::face

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();
    auto face = ndk::SharedRefBase::make<cezanne::face::Face>();
    const std::string name = std::string(cezanne::face::Face::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(face->asBinder().get(), name.c_str()), STATUS_OK);
    LOG(INFO) << "face HAL up";
    ABinderProcess_joinThreadPool();
    return 1;
}
