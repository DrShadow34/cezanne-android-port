#define LOG_TAG "cezanne-ai"

#include "Ai.h"

#include <android/binder_ibinder.h>
#include <log/log.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

namespace cezanne::ai {

using ::aidl::vendor::cezanne::ai::IAi;

namespace {

constexpr const char* kSocket = "/data/vendor/cezanne-ai/worker.sock";
constexpr const char* kPython = "/vendor/bin/cezanne-ai-python";
constexpr const char* kWorker = "/vendor/lib64/cezanne-ai/runtime/cezanne-aid.py";
constexpr int kStartMs = 20000;     /* the worker's start: Python + numpy */
constexpr int kJobMs = 3600000;     /* a reply at least every tile / hour */

ndk::ScopedAStatus error(int code, const std::string& msg) {
    return ndk::ScopedAStatus::fromServiceSpecificErrorWithMessage(code, msg.c_str());
}

/* system callers only: the AI app (system uid), root, the shell for tests */
bool callerAllowed() {
    uid_t uid = AIBinder_getCallingUid();
    return uid == 0 || uid == 1000 || uid == 2000;
}

std::string quote(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        o += c;
    }
    return o + "\"";
}

/* flat JSON object -> key: raw value (strings unquoted) */
bool parse(const std::string& j, Reply* r) {
    r->values.clear();
    size_t i = j.find('{');
    if (i == std::string::npos) return false;
    i++;
    while (i < j.size()) {
        while (i < j.size() && (isspace(j[i]) || j[i] == ',')) i++;
        if (i >= j.size() || j[i] == '}') return true;
        if (j[i] != '"') return false;
        size_t k = j.find('"', i + 1);
        if (k == std::string::npos) return false;
        std::string key = j.substr(i + 1, k - i - 1);
        i = j.find(':', k);
        if (i == std::string::npos) return false;
        i++;
        while (i < j.size() && isspace(j[i])) i++;
        std::string val;
        if (j[i] == '"') {
            i++;
            while (i < j.size() && j[i] != '"') {
                if (j[i] == '\\' && i + 1 < j.size()) i++;
                val += j[i++];
            }
            i++;
        } else {
            int depth = 0;
            while (i < j.size() && (depth || (j[i] != ',' && j[i] != '}'))) {
                if (j[i] == '[' || j[i] == '{') depth++;
                if (j[i] == ']' || j[i] == '}') depth--;
                val += j[i++];
            }
        }
        r->values[key] = val;
    }
    return true;
}

int errorCode(const std::string& msg) {
    using ::aidl::vendor::cezanne::ai::IAi;
    if (msg.find("bad size") != std::string::npos || msg.find("too small") != std::string::npos ||
        msg.find("unknown") != std::string::npos || msg.find("needs two") != std::string::npos)
        return IAi::ERROR_BAD_INPUT;
    if (msg.find("Cannot allocate") != std::string::npos || msg.find("ENOMEM") != std::string::npos ||
        msg.find("No such device") != std::string::npos)
        return IAi::ERROR_NO_MEMORY;
    return IAi::ERROR_FAILED;
}

}  // namespace

long Reply::num(const char* k) const {
    auto it = values.find(k);
    return it == values.end() ? -1 : strtol(it->second.c_str(), nullptr, 10);
}

std::string Reply::str(const char* k) const {
    auto it = values.find(k);
    return it == values.end() ? "" : it->second;
}

int Worker::spawn() {
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC)) return -errno;
    pid_t pid = fork();
    if (pid < 0) return -errno;
    if (pid == 0) {
        dup2(pipefd[1], 1);
        dup2(pipefd[1], 2);
        setsid();
        const char* argv[] = {kPython, "-u", kWorker, nullptr};
        const char* envp[] = {
                "PYTHONHOME=/vendor/lib64/cezanne-ai/python",
                "PYTHONDONTWRITEBYTECODE=1",
                "PYTHONPATH=/vendor/lib64/cezanne-ai/runtime",
                "CEZANNE_AI_SOCKET=/data/vendor/cezanne-ai/worker.sock",
                "CEZANNE_AI_MODELS=/vendor/etc/cezanne-ai",
                "HOME=/data/vendor/cezanne-ai",
                "TMPDIR=/data/vendor/cezanne-ai",
                nullptr,
        };
        execve(kPython, const_cast<char**>(argv), const_cast<char**>(envp));
        _exit(127);
    }
    close(pipefd[1]);
    /* the worker's output to logcat */
    std::thread([fd = pipefd[0]] {
        FILE* f = fdopen(fd, "re");
        char line[1024];
        while (f && fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\n")] = 0;
            __android_log_write(ANDROID_LOG_INFO, "cezanne-aid", line);
        }
        if (f) fclose(f);
    }).detach();
    ALOGI("worker started (pid %d)", pid);
    return 0;
}

int Worker::connect() {
    std::lock_guard<std::mutex> l(mLock);
    sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, kSocket, sizeof(sa.sun_path) - 1);
    bool spawned = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kStartMs);
    while (true) {
        int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (s < 0) return -errno;
        if (!::connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa))) return s;
        int err = errno;
        ::close(s);
        if (err != ENOENT && err != ECONNREFUSED) return -err;
        if (!spawned) {
            /* an old worker exited when idle: its socket file stays */
            unlink(kSocket);
            int ret = spawn();
            if (ret) return ret;
            spawned = true;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            ALOGE("worker did not come up");
            return -ETIMEDOUT;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

int Worker::send(int sock, const std::string& json, int fd0, int fd1) {
    msghdr msg = {};
    iovec iov = {const_cast<char*>(json.data()), json.size()};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) char ctrl[CMSG_SPACE(2 * sizeof(int))];
    if (fd0 >= 0) {
        msg.msg_control = ctrl;
        msg.msg_controllen = sizeof(ctrl);
        cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(2 * sizeof(int));
        int fds[2] = {fd0, fd1};
        memcpy(CMSG_DATA(c), fds, sizeof(fds));
    }
    return sendmsg(sock, &msg, MSG_NOSIGNAL) < 0 ? -errno : 0;
}

int Worker::recv(int sock, Reply* r, int timeoutMs) {
    pollfd p = {sock, POLLIN, 0};
    int ret = poll(&p, 1, timeoutMs);
    if (ret <= 0) return ret ? -errno : -ETIMEDOUT;
    char buf[4096];
    ssize_t n = ::recv(sock, buf, sizeof(buf), 0);
    if (n <= 0) return n ? -errno : -EPIPE;
    return parse(std::string(buf, n), r) ? 0 : -EPROTO;
}

ndk::ScopedAStatus Ai::job(const std::string& request, int width, int height, int input,
                           int output, const std::shared_ptr<IProgress>& progress,
                           Reply* result) {
    if (!callerAllowed()) return ndk::ScopedAStatus::fromExceptionCode(EX_SECURITY);
    if (width <= 0 || height <= 0 || input < 0 || output < 0)
        return error(IAi::ERROR_BAD_INPUT, "bad picture");
    int sock = mWorker.connect();
    if (sock < 0) return error(IAi::ERROR_FAILED, std::string("worker: ") + strerror(-sock));
    std::string req = request.substr(0, request.size() - 1) + ", \"width\": " +
                      std::to_string(width) + ", \"height\": " + std::to_string(height) +
                      ", \"order\": \"rgb\"}";
    int ret = Worker::send(sock, req, input, output);
    int total = 0;
    while (!ret) {
        Reply r;
        ret = Worker::recv(sock, &r, kJobMs);
        if (ret) break;
        if (r.has("tiles")) total = r.num("tiles");
        if (r.has("done") && progress) progress->progress(r.num("done"), total);
        if (r.has("error")) {
            ::close(sock);
            ALOGE("%s: %s", request.c_str(), r.str("error").c_str());
            return error(errorCode(r.str("error")), r.str("error"));
        }
        if (r.has("ok")) {
            ::close(sock);
            if (result) *result = r;
            return ndk::ScopedAStatus::ok();
        }
    }
    ::close(sock);
    return error(IAi::ERROR_FAILED, std::string("worker: ") + strerror(-ret));
}

ndk::ScopedAStatus Ai::upscale(const Picture& input, const ndk::ScopedFileDescriptor& output,
                               const std::shared_ptr<IProgress>& progress) {
    return job("{\"job\": \"upscale\"}", input.width, input.height, input.memory.get(),
               output.get(), progress);
}

ndk::ScopedAStatus Ai::segment(const Picture& input, SegmentModel model,
                               const ndk::ScopedFileDescriptor& mask) {
    const char* m = model == SegmentModel::PEOPLE ? "people" : "objects";
    return job(std::string("{\"job\": \"segment\", \"model\": ") + quote(m) + "}",
               input.width, input.height, input.memory.get(), mask.get(), nullptr);
}

ndk::ScopedAStatus Ai::depth(const Picture& input, const ndk::ScopedFileDescriptor& depth) {
    return job("{\"job\": \"depth\"}", input.width, input.height, input.memory.get(),
               depth.get(), nullptr);
}

ndk::ScopedAStatus Ai::portrait(const Yuv420& input, const ndk::ScopedFileDescriptor& output,
                                int32_t rotation, SegmentModel model, float strength,
                                PortraitResult* out) {
    if ((input.width & 1) || (input.height & 1))
        return error(IAi::ERROR_BAD_INPUT, "even sizes only");
    if (rotation % 90) return error(IAi::ERROR_BAD_INPUT, "rotation: a multiple of 90");
    if (!(strength > 0 && strength <= 4)) return error(IAi::ERROR_BAD_INPUT, "strength 0..4");
    const char* m = model == SegmentModel::OBJECTS ? "objects" : "people";
    char req[160];
    snprintf(req, sizeof(req),
             "{\"job\": \"portrait\", \"rotation\": %d, \"model\": \"%s\", \"strength\": %.3f}",
             ((rotation % 360) + 360) % 360, m, strength);
    Reply r;
    ndk::ScopedAStatus st = job(req, input.width, input.height, input.memory.get(), output.get(),
                                nullptr, &r);
    if (!st.isOk()) return st;
    out->subject = strtof(r.str("subject").c_str(), nullptr);
    out->depth = r.str("depth") == "true";
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Ai::night(const Yuv420& burst, int32_t frames,
                             const ndk::ScopedFileDescriptor& output, int32_t* out) {
    if ((burst.width & 1) || (burst.height & 1)) return error(IAi::ERROR_BAD_INPUT, "even sizes only");
    if (frames < 2 || frames > 8) return error(IAi::ERROR_BAD_INPUT, "2..8 frames");
    Reply r;
    ndk::ScopedAStatus st = job("{\"job\": \"night\", \"frames\": " + std::to_string(frames) + "}",
                                burst.width, burst.height, burst.memory.get(), output.get(),
                                nullptr, &r);
    if (!st.isOk()) return st;
    *out = r.num("reference");
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Ai::hdr(const Yuv420& burst, int32_t frames,
                           const std::vector<float>& exposures,
                           const ndk::ScopedFileDescriptor& output, int32_t* out) {
    if ((burst.width & 1) || (burst.height & 1)) return error(IAi::ERROR_BAD_INPUT, "even sizes only");
    if (frames < 2 || frames > 5) return error(IAi::ERROR_BAD_INPUT, "2..5 frames");
    if (exposures.size() != size_t(frames))
        return error(IAi::ERROR_BAD_INPUT, "one exposure per frame");
    std::string req = "{\"job\": \"hdr\", \"frames\": " + std::to_string(frames) +
                      ", \"exposures\": [";
    for (size_t i = 0; i < exposures.size(); i++) {
        if (!(exposures[i] > 0)) return error(IAi::ERROR_BAD_INPUT, "exposures must be positive");
        char e[32];
        snprintf(e, sizeof(e), "%s%.6g", i ? ", " : "", exposures[i]);
        req += e;
    }
    req += "]}";
    Reply r;
    ndk::ScopedAStatus st = job(req, burst.width, burst.height, burst.memory.get(), output.get(),
                                nullptr, &r);
    if (!st.isOk()) return st;
    *out = r.num("reference");
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Ai::openFrames(const Picture& input, const ndk::ScopedFileDescriptor& output,
                                  int32_t scale, std::shared_ptr<IFrameSession>* out) {
    if (!callerAllowed()) return ndk::ScopedAStatus::fromExceptionCode(EX_SECURITY);
    if (scale != 2 && scale != 4) return error(IAi::ERROR_BAD_INPUT, "scale 2 or 4");
    if (input.width <= 0 || input.height <= 0) return error(IAi::ERROR_BAD_INPUT, "bad picture");
    int sock = mWorker.connect();
    if (sock < 0) return error(IAi::ERROR_FAILED, std::string("worker: ") + strerror(-sock));
    std::string req = "{\"job\": \"frames\", \"scale\": " + std::to_string(scale) +
                      ", \"width\": " + std::to_string(input.width) +
                      ", \"height\": " + std::to_string(input.height) + ", \"order\": \"rgb\"}";
    int ret = Worker::send(sock, req, input.memory.get(), output.get());
    Reply r;
    if (!ret) ret = Worker::recv(sock, &r, kStartMs);
    if (ret || !r.has("ready")) {
        ::close(sock);
        std::string msg = ret ? strerror(-ret) : r.str("error");
        return error(ret ? IAi::ERROR_FAILED : errorCode(msg), msg);
    }
    *out = ndk::SharedRefBase::make<FrameSession>(sock);
    return ndk::ScopedAStatus::ok();
}

FrameSession::~FrameSession() {
    close();
}

ndk::ScopedAStatus FrameSession::process(int32_t frame) {
    std::lock_guard<std::mutex> l(mLock);
    if (mSock < 0) return error(::aidl::vendor::cezanne::ai::IAi::ERROR_FAILED, "closed");
    int ret = Worker::send(mSock, "{\"frame\": " + std::to_string(frame) + "}", -1, -1);
    Reply r;
    while (!ret) {
        ret = Worker::recv(mSock, &r, kJobMs);
        if (ret) break;
        if (r.has("error"))
            return error(::aidl::vendor::cezanne::ai::IAi::ERROR_FAILED, r.str("error"));
        if (r.has("done")) return ndk::ScopedAStatus::ok();
    }
    return error(::aidl::vendor::cezanne::ai::IAi::ERROR_FAILED, strerror(-ret));
}

ndk::ScopedAStatus FrameSession::close() {
    std::lock_guard<std::mutex> l(mLock);
    if (mSock >= 0) {
        Worker::send(mSock, "{\"end\": true}", -1, -1);
        Reply r;
        Worker::recv(mSock, &r, 5000);
        ::close(mSock);
        mSock = -1;
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace cezanne::ai
