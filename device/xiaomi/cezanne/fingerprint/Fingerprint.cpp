// SPDX-License-Identifier: GPL-2.0
/*
 * Fingerprint HAL (AIDL IFingerprint) for the cezanne's Goodix GF3658 optical
 * sensor under the display. Capturing and matching run in the Goodix TA in the
 * Microtrust TEE (/dev/teei_fp; teei_daemon boots the TEE and serves its
 * storage). Own code: the TA's command protocol was read from MIUI's
 * libgf_hal.so and from traces of it (interoperability), see gfctl.c and NOTES
 * "Fingerprint".
 *
 * Every TA payload starts with u8 reset_flag, u8 pad[3], u32 module (1000 core,
 * 1001 algo, 1002 sensor, 1012 tap, 1013 dsp), u32 command, i32 result; the
 * request's own fields follow from 0x1c.
 *
 * The framework (SystemUI) shows the spot, reports touches on it
 * (onPointerDown) and lights it, with its dim layer over the rest of the
 * screen; drm_hwcomposer puts the panel in its FOD brightness (hbm 2) for the
 * frames that have that layer.
 *
 * Tokens: Android's Gatekeeper / KeyMint here are the software ones
 * (-service.nonsecure), the TA only takes and gives tokens MAC'd by the TEE.
 * So the HAL stands between the two worlds:
 *  - Android side: the HMAC key those services agree on at boot comes from a
 *    fixed (all zero) key agreement key and the parameters they hand out
 *    (ISharedSecret), so the HAL derives the same key: it checks the
 *    framework's tokens (enrol, reset lockout) and signs its own for a match,
 *    with the user's secure id learned from those tokens. That makes the
 *    sensor usable as a STRONG one, exactly as trustworthy as this software
 *    KeyMint is.
 *  - TA side: the token for an enrolment comes from the TEE's own Gatekeeper
 *    TA (tee_gatekeeper.c) for a credential made on the spot.
 */
#define LOG_TAG "cezanne-fp"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnSession.h>
#include <aidl/android/hardware/security/sharedsecret/ISharedSecret.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <endian.h>
#include <fcntl.h>
#include <keymaster/android_keymaster_utils.h>
#include <keymaster/km_openssl/ckdf.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "tee_gatekeeper.h"

namespace fp = aidl::android::hardware::biometrics::fingerprint;
namespace common = aidl::android::hardware::biometrics::common;
namespace kmaidl = aidl::android::hardware::keymaster;
namespace sharedsecret = aidl::android::hardware::security::sharedsecret;
using ndk::ScopedAStatus;

namespace {

constexpr int kSensorId = 0;
// the sensor spot in panel pixels, as MIUI's HAL gives it to the TA
constexpr int kFodX = 540, kFodY = 1833, kFodR = 101;
constexpr uint32_t kGkUid = 0x7ced0001;  // our credential in the TEE's Gatekeeper

// TA results (gf_error)
constexpr int kNotMatch = 1008, kPartial = 1013, kDirty = 1014, kDuplicateFinger = 1015,
              kDuplicateArea = 1047, kTooFast = 1096, kAlgoDirty = 1103;

#define CMD_FP_CMD _IO('T', 2)
#define GF_IOC_INIT _IOR('g', 0, uint8_t)
#define GF_IOC_RESET _IO('g', 2)
#define GF_IOC_ENABLE_IRQ _IO('g', 3)
#define GF_IOC_ENABLE_SPI_CLK _IOW('g', 5, uint32_t)
#define GF_IOC_DISABLE_SPI_CLK _IO('g', 6)
#define GF_IOC_ENABLE_POWER _IO('g', 7)
constexpr size_t kIoLen = 0x96000;

struct Msg {
    uint8_t b[0x400] = {};
    void u8(size_t off, uint8_t v) { b[off] = v; }
    void u16(size_t off, uint16_t v) { memcpy(b + off, &v, 2); }
    void u32(size_t off, uint32_t v) { memcpy(b + off, &v, 4); }
    void u64(size_t off, uint64_t v) { memcpy(b + off, &v, 8); }
    uint16_t g16(size_t off) const { uint16_t v; memcpy(&v, b + off, 2); return v; }
    uint32_t g32(size_t off) const { uint32_t v; memcpy(&v, b + off, 4); return v; }
    uint64_t g64(size_t off) const { uint64_t v; memcpy(&v, b + off, 8); return v; }
};

// ---- the Goodix TA

class Ta {
  public:
    bool open() {
        if (mTee >= 0) return true;
        mDev = ::open("/dev/goodix_fp", O_RDWR | O_CLOEXEC);
        // refused until the TEE has booted (teei_daemon)
        mTee = ::open("/dev/teei_fp", O_RDWR | O_CLOEXEC);
        if (mDev < 0 || mTee < 0) {
            if (mDev >= 0) close(mDev);
            if (mTee >= 0) close(mTee);
            mDev = mTee = -1;
            return false;
        }
        if (!mIo) mIo = static_cast<uint8_t*>(calloc(1, kIoLen));
        return mIo != nullptr;
    }

    // the TA's result (0 ok, gf_error), or -errno
    int cmd(uint32_t module, uint32_t sub, Msg& m, uint32_t len) {
        uint32_t speed = 1;
        m.b[0] = 0;
        m.u32(4, module);
        m.u32(8, sub);
        m.u32(12, 0);
        memset(mIo, 0, 16 + len);
        memcpy(mIo + 12, &len, 4);
        memcpy(mIo + 16, m.b, len);
        // as the vendor HAL: the SPI clock only around a TA command
        ioctl(mDev, GF_IOC_ENABLE_SPI_CLK, &speed);
        int ret = ioctl(mTee, CMD_FP_CMD, mIo);
        int err = errno;
        ioctl(mDev, GF_IOC_DISABLE_SPI_CLK);
        if (ret) {
            LOG(ERROR) << "TA " << module << "/" << sub << ": " << strerror(err);
            return -err;
        }
        memcpy(m.b, mIo + 16, len);
        int32_t status;
        memcpy(&status, mIo, 4);
        ret = status ? status : static_cast<int32_t>(m.g32(12));
        if (ret && !(module == 1013 && ret == 1001))
            LOG(INFO) << "TA " << module << "/" << sub << " -> " << ret;
        return ret;
    }
    int cmd(uint32_t module, uint32_t sub, uint32_t len) {
        Msg m;
        return cmd(module, sub, m, len);
    }

    // MIUI's start sequence (gfctl.c); the sample count for an enrolment comes back
    bool init() {
        uint8_t route;
        ioctl(mDev, GF_IOC_ENABLE_POWER);
        ioctl(mDev, GF_IOC_RESET);
        cmd(1012, 0, 0x1c);  // startTap
        cmd(1002, 9, 0x20);  // wakeup
        cmd(1002, 0, 0x1c);  // detect init
        cmd(1002, 1, 0x2c);  // detect sensor
        ioctl(mDev, GF_IOC_INIT, &route);
        ioctl(mDev, GF_IOC_ENABLE_IRQ);
        cmd(1013, 0, 0x24);  // dsp init (answers 1001, as on MIUI)
        Msg s;               // sensor init: product id ("cezanne" = 4), panel 8
        s.u32(0x1b8, 4);
        s.u32(0x1bc, 8);
        int ret = cmd(1002, 2, s, 0x1c0);
        if (ret) return false;
        enrollSamples = s.g32(0x28);  // gf_config at 0x20: 32 fingers, 5 per user, 30 samples
        if (enrollSamples < 1 || enrollSamples > 100) enrollSamples = 30;
        Msg a;               // algo init
        a.u32(0x28, 1);
        if (cmd(1001, 0, a, 0x230)) return false;
        cmd(1002, 8, 0x1c);   // sleep
        cmd(1000, 13, 0x1c);  // init finish
        return true;
    }

    int enrollSamples = 30;

  private:
    int mDev = -1, mTee = -1;
    uint8_t* mIo = nullptr;
};

// CLOCK_BOOTTIME, the clock of KeyMint's token timestamps
int64_t nowMs() {
    timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return static_cast<int64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

// ---- Android's auth token key

// The key the software KeyMint and Gatekeeper MAC tokens with: CKDF of their all-zero key
// agreement key (kFakeAgreementKey / Keys::kak) over every ISharedSecret's parameters, in
// keystore2's (sorted) order. Read, not negotiated: the HAL is no participant.
std::vector<uint8_t> androidHmacKey() {
    std::vector<sharedsecret::SharedSecretParameters> params;
    std::vector<std::string> names;
    AServiceManager_forEachDeclaredInstance(
            sharedsecret::ISharedSecret::descriptor, &names, [](const char* instance, void* ctx) {
                static_cast<std::vector<std::string>*>(ctx)->push_back(instance);
            });
    for (const auto& n : names) {
        std::string name = std::string(sharedsecret::ISharedSecret::descriptor) + "/" + n;
        auto s = sharedsecret::ISharedSecret::fromBinder(
                ndk::SpAIBinder(AServiceManager_waitForService(name.c_str())));
        sharedsecret::SharedSecretParameters p;
        if (!s || !s->getSharedSecretParameters(&p).isOk()) {
            LOG(ERROR) << "no shared secret parameters from " << name;
            return {};
        }
        params.push_back(p);
    }
    std::sort(params.begin(), params.end(), [](const auto& a, const auto& b) {
        return a.seed != b.seed ? a.seed < b.seed : a.nonce < b.nonce;
    });
    ::keymaster::KeymasterKeyBlob kak, key;
    if (!kak.Reset(32) || !key.Reset(32)) return {};
    memset(kak.writable_data(), 0, 32);
    const char* kLabel = sharedsecret::ISharedSecret::KEY_AGREEMENT_LABEL;
    ::keymaster::KeymasterBlob label(reinterpret_cast<const uint8_t*>(kLabel), strlen(kLabel));
    std::vector<::keymaster::KeymasterBlob> context;
    for (const auto& p : params) {
        context.emplace_back(p.seed.data(), p.seed.size());
        context.emplace_back(p.nonce.data(), p.nonce.size());
    }
    if (::keymaster::ckdf(kak, label, reinterpret_cast<keymaster_blob_t*>(context.data()),
                          context.size(), &key) != KM_ERROR_OK)
        return {};
    return std::vector<uint8_t>(key.key_material, key.key_material + key.key_material_size);
}

// HMAC-SHA256 over hw_auth_token_t without its MAC: u8 version 0, u64 challenge, u64 user
// id, u64 authenticator id, u32 type and u64 timestamp in network order
std::vector<uint8_t> tokenMac(const kmaidl::HardwareAuthToken& t, const std::vector<uint8_t>& key) {
    uint8_t b[37] = {};
    uint32_t type = htobe32(static_cast<uint32_t>(t.authenticatorType));
    uint64_t ts = htobe64(static_cast<uint64_t>(t.timestamp.milliSeconds));
    memcpy(b + 1, &t.challenge, 8);
    memcpy(b + 9, &t.userId, 8);
    memcpy(b + 17, &t.authenticatorId, 8);
    memcpy(b + 25, &type, 4);
    memcpy(b + 29, &ts, 8);
    std::vector<uint8_t> mac(32);
    unsigned int len = 32;
    if (key.empty() || !HMAC(EVP_sha256(), key.data(), key.size(), b, sizeof(b), mac.data(), &len))
        mac.assign(32, 0);
    return mac;
}

// ---- the engine: one worker thread owns the TA

class Engine {
  public:
    enum class Op { NONE, ENROLL, AUTH, DETECT };

    Engine() {
        mWorker = std::thread([this] { run(); });
        post([this] { start(); });
    }

    void post(std::function<void()> fn) {
        std::lock_guard<std::mutex> lock(mLock);
        mJobs.push_back(std::move(fn));
        mCond.notify_one();
    }

    void setCallback(std::shared_ptr<fp::ISessionCallback> cb, int userId) {
        post([this, cb, userId] {
            mCb = cb;
            mGid = userId;
            loadUser();
            if (!mReady) return;
            Msg g;  // setActiveGroup: the templates of this user
            g.u32(0x1c, mGid);
            strcpy(reinterpret_cast<char*>(g.b) + 0x20, "/data/vendor/goodix/fpdata");
            mTa.cmd(1000, 0, g, 0x120);
        });
    }

    void generateChallenge() {
        post([this] {
            Msg m;
            int ret = mReady ? mTa.cmd(1000, 2, m, 0x28) : -1;  // preEnroll
            mChallenge = ret ? 0 : m.g64(0x20);
            if (ret) return error(fp::Error::HW_UNAVAILABLE);
            if (mCb) mCb->onChallengeGenerated(mChallenge);
        });
    }

    void revokeChallenge(int64_t challenge) {
        post([this, challenge] {
            if (mReady) mTa.cmd(1000, 4, 0x1c);  // postEnroll
            mChallenge = 0;
            if (mCb) mCb->onChallengeRevoked(challenge);
        });
    }

    void enroll(const kmaidl::HardwareAuthToken& hat) {
        post([this, hat] {
            if (!mReady) return error(fp::Error::HW_UNAVAILABLE);
            if (mOp != Op::NONE) stop();
            if (!mChallenge || static_cast<uint64_t>(hat.challenge) != mChallenge) {
                LOG(ERROR) << "enroll: the token is not for our challenge";
                return error(fp::Error::UNABLE_TO_PROCESS);
            }
            if (!verified(hat)) {
                LOG(ERROR) << "enroll: the token's MAC is wrong";
                return error(fp::Error::UNABLE_TO_PROCESS);
            }
            if (mSid != static_cast<uint64_t>(hat.userId)) {
                mSid = hat.userId;
                saveUser();
            }
            // a token the TA accepts: from the TEE's Gatekeeper, for a credential of ours
            uint8_t pw[32], handle[TEE_GK_HANDLE_LEN], token[TEE_GK_TOKEN_LEN];
            int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            bool rnd = fd >= 0 && read(fd, pw, sizeof(pw)) == sizeof(pw);
            if (fd >= 0) close(fd);
            int ret = rnd ? tee_gk_enroll(kGkUid, pw, sizeof(pw), handle) : -1;
            if (!ret) ret = tee_gk_verify(kGkUid, mChallenge, handle, pw, sizeof(pw), token);
            if (ret) {
                LOG(ERROR) << "enroll: TEE gatekeeper: " << ret;
                return error(fp::Error::UNABLE_TO_PROCESS);
            }
            Msg m;
            m.u32(0x1c, mGid);
            memcpy(m.b + 0x21, token, sizeof(token));
            ret = mTa.cmd(1000, 3, m, 0x6c);
            if (ret) {
                LOG(ERROR) << "enroll: the TA refused: " << ret;
                return error(ret == 1007 ? fp::Error::NO_SPACE : fp::Error::UNABLE_TO_PROCESS);
            }
            mTa.cmd(1001, 20, 0x30);  // no sensor ids chosen yet
            mPresses = 0;
            mOp = Op::ENROLL;
            LOG(INFO) << "enrolment started, " << mTa.enrollSamples << " samples";
        });
    }

    void authenticate(int64_t operationId) {
        post([this, operationId] {
            if (!mReady) return error(fp::Error::HW_UNAVAILABLE);
            if (mOp != Op::NONE) stop();
            mTa.cmd(1000, 1, 0x28);  // authenticate
            Msg s;
            s.u32(0x20, 1);
            mTa.cmd(1000, 11, s, 0x24);  // screen on
            mOperationId = operationId;
            mOp = Op::AUTH;
        });
    }

    void detectInteraction() {
        post([this] {
            if (mOp != Op::NONE) stop();
            mOp = Op::DETECT;
        });
    }

    void cancel() {
        post([this] {
            if (mOp == Op::NONE) return;
            stop();
            error(fp::Error::CANCELED);
        });
    }

    void enumerate() {
        post([this] {
            if (mCb) mCb->onEnrollmentsEnumerated(enrolled());
        });
    }

    // the id keys bound to "this set of fingers" carry: 0 without fingers, new with a new one
    void authenticatorId(bool renew) {
        post([this, renew] {
            bool any = !enrolled().empty();
            if (!any && mAuthId) {
                mAuthId = 0;
                saveUser();
            } else if (any && (renew || !mAuthId)) {
                newAuthId();
            }
            if (!mCb) return;
            if (renew)
                mCb->onAuthenticatorIdInvalidated(mAuthId);
            else
                mCb->onAuthenticatorIdRetrieved(mAuthId);
        });
    }

    void remove(const std::vector<int32_t>& ids) {
        post([this, ids] {
            std::vector<int32_t> removed;
            for (int32_t id : ids) {
                Msg m;
                m.u32(0x1c, mGid);
                m.u32(0x20, id);
                if (mReady && !mTa.cmd(1000, 6, m, 0x78)) removed.push_back(id);
            }
            LOG(INFO) << removed.size() << " of " << ids.size() << " fingers removed";
            if (enrolled().empty() && mAuthId) {
                mAuthId = 0;
                saveUser();
            }
            if (removed.size() != ids.size()) error(fp::Error::UNABLE_TO_REMOVE);
            if (mCb) mCb->onEnrollmentsRemoved(removed);
        });
    }

    void resetLockout(const kmaidl::HardwareAuthToken& hat) {
        post([this, hat] {
            // comes with every password unlock: also where the user's secure id is learned
            if (!verified(hat)) {
                LOG(ERROR) << "reset lockout: the token's MAC is wrong";
                return error(fp::Error::UNABLE_TO_PROCESS);
            }
            if (mSid != static_cast<uint64_t>(hat.userId)) {
                mSid = hat.userId;
                saveUser();
            }
            mFails = 0;
            mLockedUntil = 0;
            if (mCb) mCb->onLockoutCleared();
        });
    }

    void closed() {
        post([this] {
            if (mOp != Op::NONE) stop();
            if (mCb) mCb->onSessionClosed();
        });
    }

    // binder threads
    void pointerDown(float x, float y) {
        mDown = true;
        {
            std::lock_guard<std::mutex> lock(mUiLock);
            mUiReady = false;
        }
        post([this, x, y] { press(static_cast<int>(x), static_cast<int>(y)); });
    }
    void pointerUp() {
        mDown = false;
    }
    void uiReady() {
        std::lock_guard<std::mutex> lock(mUiLock);
        mUiReady = true;
        mUiCond.notify_all();
    }

  private:
    void run() {
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lock(mLock);
                mCond.wait(lock, [this] { return !mJobs.empty(); });
                fn = std::move(mJobs.front());
                mJobs.pop_front();
            }
            fn();
        }
    }

    // the TEE boots a moment after /data is there: until then the TA's device refuses
    void start() {
        for (int i = 0; i < 120 && !mTa.open(); i++) sleep(1);
        if (!mTa.open()) {
            LOG(ERROR) << "no TEE: /dev/teei_fp / /dev/goodix_fp: " << strerror(errno);
            return;
        }
        mReady = mTa.init();
        LOG(INFO) << "Goodix TA " << (mReady ? "ready" : "init failed") << ", "
                  << mTa.enrollSamples << " samples per enrolment";
    }

    void error(fp::Error e) {
        if (mCb) mCb->onError(e, 0);
    }

    // per user: the secure id (from the framework's tokens) and the authenticator id
    std::string userFile() const { return "/data/vendor/cezanne-fp/user" + std::to_string(mGid); }
    void loadUser() {
        mSid = mAuthId = 0;
        std::ifstream f(userFile());
        f >> mSid >> mAuthId;
    }
    void saveUser() {
        std::ofstream f(userFile(), std::ios::trunc);
        f << mSid << " " << mAuthId << "\n";
        if (!f) PLOG(ERROR) << userFile();
    }
    void newAuthId() {
        do {
            RAND_bytes(reinterpret_cast<uint8_t*>(&mAuthId), sizeof(mAuthId));
            mAuthId &= INT64_MAX;
        } while (!mAuthId);
        saveUser();
    }

    // a token of Android's Gatekeeper / KeyMint; the key again if they have a new one
    bool verified(const kmaidl::HardwareAuthToken& hat) {
        for (int i = 0; i < 2; i++) {
            if (mHmacKey.empty() || i) mHmacKey = androidHmacKey();
            if (!mHmacKey.empty() && tokenMac(hat, mHmacKey) == hat.mac) return true;
        }
        return false;
    }
    void acquired(fp::AcquiredInfo a) {
        if (mCb) mCb->onAcquired(a, 0);
    }

    std::vector<int32_t> enrolled() {
        std::vector<int32_t> ids;
        Msg m;
        if (!mReady || mTa.cmd(1000, 7, m, 0x70)) return ids;
        uint32_t n = std::min<uint32_t>(m.g32(0x1c), 5);
        for (uint32_t i = 0; i < n; i++) ids.push_back(m.g32(0x48 + 4 * i));
        return ids;
    }

    void stop() {
        if (mOp == Op::ENROLL || mOp == Op::AUTH) {
            mTa.cmd(1000, 8, 0x1c);  // cancel
            mTa.cmd(1002, 8, 0x1c);  // sleep
        }
        mOp = Op::NONE;
    }

    // capture (1 enrol, 2 authenticate) and hand the touch to the TA
    int capture(int what, int x, int y) {
        Msg c;
        c.u32(0x20, what);
        c.u64(0x28, 1);  // sensor ids: the one sensor
        c.u32(0x3c, 1);
        if (what == 1) c.u32(0x44, mPresses);
        int ret = mTa.cmd(1002, 3, c, 0x48);
        if (ret) return ret;
        Msg t;  // read image, with where the finger is
        t.u64(0x20, 1);
        t.u32(0x2c, x);
        t.u32(0x30, y);
        t.u32(0x34, kFodX);
        t.u32(0x38, kFodY);
        t.u32(0x3c, 0x43844000);  // 264.5f, MIUI's value
        t.u32(0x40, kFodR);
        return mTa.cmd(1002, 101, t, 0x50);
    }

    void press(int x, int y) {
        if (mOp == Op::NONE || !mReady) return;
        if (mOp == Op::DETECT) {
            mOp = Op::NONE;
            if (mCb) mCb->onInteractionDetected();
            return;
        }
        if (mOp == Op::AUTH && mLockedUntil > nowMs()) {
            if (mCb) mCb->onLockoutTimed(mLockedUntil - nowMs());
            return;
        }
        acquired(fp::AcquiredInfo::START);
        // the capture waits for the frame with the white dot (onUiReady; the dim layer
        // and with it the panel's FOD brightness come within a frame or two of it) and a
        // few more for the panel (MIUI captures ~200 ms after the touch)
        {
            std::unique_lock<std::mutex> lock(mUiLock);
            mUiCond.wait_for(lock, std::chrono::milliseconds(400), [this] { return mUiReady; });
        }
        usleep(80000);
        if (!mDown) {
            acquired(fp::AcquiredInfo::TOO_FAST);
            return;
        }
        mTa.cmd(1002, 9, 0x20);  // wakeup
        if (mOp == Op::ENROLL)
            enrollPress(x, y);
        else
            authPress(x, y);
    }

    void quality(int ret) {
        acquired(ret == kPartial ? fp::AcquiredInfo::PARTIAL
                 : ret == kDirty || ret == kAlgoDirty ? fp::AcquiredInfo::SENSOR_DIRTY
                 : ret == kTooFast ? fp::AcquiredInfo::TOO_FAST
                 : ret == kDuplicateArea ? fp::AcquiredInfo::IMMOBILE
                                         : fp::AcquiredInfo::INSUFFICIENT);
    }

    void enrollPress(int x, int y) {
        mPresses++;
        usleep(32000);  // the vendor HAL's wait before an enrolment capture
        int ret = capture(1, x, y);
        Msg e;
        if (!ret) {
            e.u16(0x28, mTa.enrollSamples);
            e.u64(0x30, 1);
            e.u8(0x38, 1);
            ret = mTa.cmd(1001, 1, e, 0xb0);  // enrol the image
        }
        mTa.cmd(1002, 8, 0x1c);  // sleep
        if (ret) {
            LOG(INFO) << "enrol press " << mPresses << ": " << ret
                      << (ret == kDuplicateFinger ? " (this finger is enrolled already)" : "");
            return quality(ret);
        }
        uint32_t gid = e.g32(0x1c), fid = e.g32(0x20);
        int remaining = e.g16(0x28);
        LOG(INFO) << "enrol press " << mPresses << ": " << remaining << " to go";
        acquired(fp::AcquiredInfo::GOOD);
        if (remaining == 0) {
            Msg s;  // save the templates
            s.u32(0x1c, gid);
            s.u32(0x20, fid);
            ret = mTa.cmd(1000, 9, s, 0x24);
            mOp = Op::NONE;
            if (ret) {
                LOG(ERROR) << "saving the finger failed: " << ret;
                return error(fp::Error::UNABLE_TO_PROCESS);
            }
            newAuthId();  // a new finger: keys bound to the old set are invalid
            LOG(INFO) << "finger enrolled";
        }
        if (mCb) mCb->onEnrollmentProgress(static_cast<int32_t>(fid), remaining);
    }

    // MIUI's unlock sequence (gfctl.c auth)
    void authPress(int x, int y) {
        uint32_t fid = 0;
        int ret = -1;
        mTa.cmd(1001, 20, 0x30);
        for (int i = 0; i < 3 && mDown; i++) {
            if (i) mTa.cmd(1001, 4, 0x378);
            ret = capture(2, x, y);
            if (ret) continue;
            Msg m;
            m.u32(0x24, 1);
            m.u32(0x58, 2);
            m.u32(0x88, 1);
            m.u32(0x90, 0x00010001);
            m.u32(0x94, 0x14);
            ret = mTa.cmd(1001, 2, m, 0xe8);  // match
            if (!ret) {
                fid = m.g32(0x30);
                break;
            }
        }
        mTa.cmd(1001, 4, 0x378);
        Msg a;
        a.u32(0x20, 1);
        a.u32(0x28, 1);
        mTa.cmd(1001, 20, a, 0x30);
        mTa.cmd(1002, 8, 0x1c);  // sleep
        if (!ret) {
            Msg s;  // the template learns from the match
            s.u32(0x1c, fid);
            mTa.cmd(1001, 21, s, 0x20);
        }
        mTa.cmd(1001, 24, 0x1c);
        if (!ret) {
            Msg s;
            s.u32(0x1c, 1);
            mTa.cmd(1000, 11, s, 0x24);  // screen
            mOp = Op::NONE;
            mFails = 0;
            acquired(fp::AcquiredInfo::GOOD);
            if (!mAuthId) newAuthId();
            kmaidl::HardwareAuthToken hat;
            hat.challenge = mOperationId;
            hat.userId = mSid;
            hat.authenticatorId = mAuthId;
            hat.authenticatorType = kmaidl::HardwareAuthenticatorType::FINGERPRINT;
            hat.timestamp.milliSeconds = nowMs();
            if (mHmacKey.empty()) mHmacKey = androidHmacKey();
            hat.mac = tokenMac(hat, mSid ? mHmacKey : std::vector<uint8_t>());
            LOG(INFO) << "finger matched" << (mSid ? "" : " (no secure id yet: unsigned token)");
            if (mCb) mCb->onAuthenticationSucceeded(static_cast<int32_t>(fid), hat);
            return;
        }
        if (ret != kNotMatch) {
            LOG(INFO) << "authenticate: " << ret;
            return quality(ret);
        }
        acquired(fp::AcquiredInfo::GOOD);
        if (mCb) mCb->onAuthenticationFailed();
        if (++mFails >= 20) {
            mLockedUntil = INT64_MAX;
            if (mCb) mCb->onLockoutPermanent();
        } else if (mFails % 5 == 0) {
            mLockedUntil = nowMs() + 30000;
            if (mCb) mCb->onLockoutTimed(30000);
            // the framework waits for the end from here
            std::thread([this] {
                sleep(30);
                post([this] {
                    if (!mLockedUntil || mLockedUntil > nowMs()) return;
                    mLockedUntil = 0;
                    if (mCb) mCb->onLockoutCleared();
                });
            }).detach();
        }
    }

    Ta mTa;
    bool mReady = false;
    std::shared_ptr<fp::ISessionCallback> mCb;
    uint32_t mGid = 0;
    uint64_t mChallenge = 0;
    int64_t mOperationId = 0;
    Op mOp = Op::NONE;
    int mPresses = 0, mFails = 0;
    uint64_t mSid = 0, mAuthId = 0;
    std::vector<uint8_t> mHmacKey;
    int64_t mLockedUntil = 0;

    std::atomic<bool> mDown{false};
    std::mutex mUiLock;
    std::condition_variable mUiCond;
    bool mUiReady = false;

    std::mutex mLock;
    std::condition_variable mCond;
    std::deque<std::function<void()>> mJobs;
    std::thread mWorker;
};

class Cancel : public common::BnCancellationSignal {
  public:
    explicit Cancel(Engine* e) : mEngine(e) {}
    ScopedAStatus cancel() override {
        mEngine->cancel();
        return ScopedAStatus::ok();
    }

  private:
    Engine* mEngine;
};

class Session : public fp::BnSession {
  public:
    explicit Session(Engine* e) : mEngine(e) {}

    ScopedAStatus generateChallenge() override {
        mEngine->generateChallenge();
        return ScopedAStatus::ok();
    }
    ScopedAStatus revokeChallenge(int64_t challenge) override {
        mEngine->revokeChallenge(challenge);
        return ScopedAStatus::ok();
    }
    ScopedAStatus enroll(const kmaidl::HardwareAuthToken& hat,
                         std::shared_ptr<common::ICancellationSignal>* out) override {
        mEngine->enroll(hat);
        *out = ndk::SharedRefBase::make<Cancel>(mEngine);
        return ScopedAStatus::ok();
    }
    ScopedAStatus authenticate(int64_t operationId,
                               std::shared_ptr<common::ICancellationSignal>* out) override {
        mEngine->authenticate(operationId);
        *out = ndk::SharedRefBase::make<Cancel>(mEngine);
        return ScopedAStatus::ok();
    }
    ScopedAStatus detectInteraction(std::shared_ptr<common::ICancellationSignal>* out) override {
        mEngine->detectInteraction();
        *out = ndk::SharedRefBase::make<Cancel>(mEngine);
        return ScopedAStatus::ok();
    }
    ScopedAStatus enumerateEnrollments() override {
        mEngine->enumerate();
        return ScopedAStatus::ok();
    }
    ScopedAStatus removeEnrollments(const std::vector<int32_t>& ids) override {
        mEngine->remove(ids);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getAuthenticatorId() override {
        mEngine->authenticatorId(false);
        return ScopedAStatus::ok();
    }
    ScopedAStatus invalidateAuthenticatorId() override {
        mEngine->authenticatorId(true);
        return ScopedAStatus::ok();
    }
    ScopedAStatus resetLockout(const kmaidl::HardwareAuthToken& hat) override {
        mEngine->resetLockout(hat);
        return ScopedAStatus::ok();
    }
    ScopedAStatus close() override {
        mEngine->closed();
        return ScopedAStatus::ok();
    }
    ScopedAStatus onPointerDown(int32_t, int32_t x, int32_t y, float, float) override {
        mEngine->pointerDown(x, y);
        return ScopedAStatus::ok();
    }
    ScopedAStatus onPointerUp(int32_t) override {
        mEngine->pointerUp();
        return ScopedAStatus::ok();
    }
    ScopedAStatus onUiReady() override {
        mEngine->uiReady();
        return ScopedAStatus::ok();
    }
    ScopedAStatus authenticateWithContext(int64_t operationId, const common::OperationContext&,
                                          std::shared_ptr<common::ICancellationSignal>* out) override {
        return authenticate(operationId, out);
    }
    ScopedAStatus enrollWithContext(const kmaidl::HardwareAuthToken& hat,
                                    const common::OperationContext&,
                                    std::shared_ptr<common::ICancellationSignal>* out) override {
        return enroll(hat, out);
    }
    ScopedAStatus detectInteractionWithContext(
            const common::OperationContext&,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        return detectInteraction(out);
    }
    ScopedAStatus onPointerDownWithContext(const fp::PointerContext& c) override {
        mEngine->pointerDown(c.x, c.y);
        return ScopedAStatus::ok();
    }
    ScopedAStatus onPointerUpWithContext(const fp::PointerContext&) override {
        mEngine->pointerUp();
        return ScopedAStatus::ok();
    }
    ScopedAStatus onContextChanged(const common::OperationContext&) override {
        return ScopedAStatus::ok();
    }
    ScopedAStatus onPointerCancelWithContext(const fp::PointerContext&) override {
        mEngine->pointerUp();
        return ScopedAStatus::ok();
    }
    ScopedAStatus setIgnoreDisplayTouches(bool) override { return ScopedAStatus::ok(); }

    std::shared_ptr<fp::ISessionCallback> mCb;

  private:
    Engine* mEngine;
};

class Fingerprint : public fp::BnFingerprint {
  public:
    ScopedAStatus getSensorProps(std::vector<fp::SensorProps>* out) override {
        fp::SensorProps p;
        p.commonProps.sensorId = kSensorId;
        p.commonProps.sensorStrength = common::SensorStrength::STRONG;
        p.commonProps.maxEnrollmentsPerUser = 5;
        common::ComponentInfo c;
        c.componentId = "FingerprintSensor";
        c.hardwareVersion = "Goodix GF3658";
        c.firmwareVersion = "TEE";
        c.serialNumber = "";
        c.softwareVersion = "cezanne";
        p.commonProps.componentInfo = {c};
        p.sensorType = fp::FingerprintSensorType::UNDER_DISPLAY_OPTICAL;
        fp::SensorLocation l;
        l.sensorLocationX = kFodX;
        l.sensorLocationY = kFodY;
        l.sensorRadius = kFodR;
        l.sensorShape = fp::SensorShape::CIRCLE;
        p.sensorLocations = {l};
        p.supportsNavigationGestures = false;
        p.supportsDetectInteraction = true;
        p.halHandlesDisplayTouches = false;
        p.halControlsIllumination = false;
        *out = {p};
        return ScopedAStatus::ok();
    }

    ScopedAStatus createSession(int32_t sensorId, int32_t userId,
                                const std::shared_ptr<fp::ISessionCallback>& cb,
                                std::shared_ptr<fp::ISession>* out) override {
        if (sensorId != kSensorId) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        auto s = ndk::SharedRefBase::make<Session>(&mEngine);
        s->mCb = cb;
        mEngine.setCallback(cb, userId);
        *out = s;
        return ScopedAStatus::ok();
    }

  private:
    Engine mEngine;
};

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    auto hal = ndk::SharedRefBase::make<Fingerprint>();
    const std::string name = std::string(Fingerprint::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(hal->asBinder().get(), name.c_str()), STATUS_OK);
    LOG(INFO) << "fingerprint HAL up";
    ABinderProcess_joinThreadPool();
    return 1;
}
