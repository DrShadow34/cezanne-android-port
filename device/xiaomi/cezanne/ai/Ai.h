/*
 * vendor.cezanne.ai.IAi: neural networks on the APU (MDLA). The networks run
 * in cezanne-aid, cezanne-linux-port's cezanne-upscaled (Python + numpy, the
 * reverse-engineered MDLA command builder) for Android: started on demand,
 * root (the MDLA reaches all memory: /dev/cezanne-apu stays root's), one
 * SOCK_SEQPACKET connection per job, JSON + two memfds (SCM_RIGHTS). This
 * service is the binder front for system callers.
 */
#pragma once

#include <aidl/vendor/cezanne/ai/BnAi.h>
#include <aidl/vendor/cezanne/ai/BnFrameSession.h>

#include <map>
#include <mutex>
#include <string>

namespace cezanne::ai {

using ::aidl::vendor::cezanne::ai::BnAi;
using ::aidl::vendor::cezanne::ai::BnFrameSession;
using ::aidl::vendor::cezanne::ai::IFrameSession;
using ::aidl::vendor::cezanne::ai::IProgress;
using ::aidl::vendor::cezanne::ai::Picture;
using ::aidl::vendor::cezanne::ai::PortraitResult;
using ::aidl::vendor::cezanne::ai::SegmentModel;
using ::aidl::vendor::cezanne::ai::Yuv420;

/* a reply of the worker: a flat JSON object */
struct Reply {
    std::map<std::string, std::string> values;  /* raw JSON values */
    bool has(const char* k) const { return values.count(k); }
    long num(const char* k) const;
    std::string str(const char* k) const;
};

class Worker {
  public:
    /* a connected socket to the worker (started if needed), or -errno */
    int connect();
    static int send(int sock, const std::string& json, int fd0, int fd1);
    static int recv(int sock, Reply* r, int timeoutMs);

  private:
    int spawn();
    std::mutex mLock;
};

class FrameSession : public BnFrameSession {
  public:
    explicit FrameSession(int sock) : mSock(sock) {}
    ~FrameSession() override;
    ndk::ScopedAStatus process(int32_t frame) override;
    ndk::ScopedAStatus close() override;

  private:
    std::mutex mLock;
    int mSock;
};

class Ai : public BnAi {
  public:
    ndk::ScopedAStatus upscale(const Picture& input, const ndk::ScopedFileDescriptor& output,
                               const std::shared_ptr<IProgress>& progress) override;
    ndk::ScopedAStatus segment(const Picture& input, SegmentModel model,
                               const ndk::ScopedFileDescriptor& mask) override;
    ndk::ScopedAStatus depth(const Picture& input, const ndk::ScopedFileDescriptor& depth) override;
    ndk::ScopedAStatus portrait(const Yuv420& input, const ndk::ScopedFileDescriptor& output,
                                int32_t rotation, SegmentModel model, float strength,
                                PortraitResult* out) override;
    ndk::ScopedAStatus night(const Yuv420& burst, int32_t frames,
                             const ndk::ScopedFileDescriptor& output, int32_t* out) override;
    ndk::ScopedAStatus hdr(const Yuv420& burst, int32_t frames, const std::vector<float>& exposures,
                           const ndk::ScopedFileDescriptor& output, int32_t* out) override;
    ndk::ScopedAStatus openFrames(const Picture& input, const ndk::ScopedFileDescriptor& output,
                                  int32_t scale, std::shared_ptr<IFrameSession>* out) override;

  private:
    ndk::ScopedAStatus job(const std::string& request, int width, int height, int input,
                           int output, const std::shared_ptr<IProgress>& progress,
                           Reply* result = nullptr);
    Worker mWorker;
};

}  // namespace cezanne::ai
