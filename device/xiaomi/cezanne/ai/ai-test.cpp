/*
 * cezanne-ai-test: calls vendor.cezanne.ai from the shell (root or shell).
 *   cezanne-ai-test depth|segment|people <in.rgb> <w> <h> <out>
 *   cezanne-ai-test upscale <in.rgb> <w> <h> <out.rgb>
 *   cezanne-ai-test portrait <in.i420> <w> <h> <out.i420> [rotation [objects]]
 */
#include <aidl/vendor/cezanne/ai/BnProgress.h>
#include <aidl/vendor/cezanne/ai/IAi.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

using namespace aidl::vendor::cezanne::ai;

class Progress : public BnProgress {
    ndk::ScopedAStatus progress(int32_t done, int32_t total) override {
        printf("  %d / %d\n", done, total);
        return ndk::ScopedAStatus::ok();
    }
};

static int memfd(const char* name, size_t size, const void* data) {
    int fd = memfd_create(name, MFD_CLOEXEC);
    ftruncate(fd, size);
    if (data) pwrite(fd, data, size, 0);
    return fd;
}

int main(int argc, char** argv) {
    if (argc < 6) return 1;
    ABinderProcess_startThreadPool();
    auto ai = IAi::fromBinder(ndk::SpAIBinder(
            AServiceManager_waitForService("vendor.cezanne.ai.IAi/default")));
    if (!ai) return 1;
    std::string op = argv[1];
    int w = atoi(argv[3]), h = atoi(argv[4]);
    std::ifstream in(argv[2], std::ios::binary);
    std::vector<char> rgb((std::istreambuf_iterator<char>(in)), {});
    if (op == "portrait") {
        size_t n = size_t(w) * h + 2 * size_t(w / 2) * (h / 2);
        if (rgb.size() < n) return 1;
        Yuv420 yuv;
        yuv.memory = ndk::ScopedFileDescriptor(memfd("in", n, rgb.data()));
        yuv.width = w;
        yuv.height = h;
        int outFd = memfd("out", n, nullptr);
        PortraitResult r;
        auto t0 = std::chrono::steady_clock::now();
        auto st = ai->portrait(yuv, ndk::ScopedFileDescriptor(dup(outFd)),
                               argc > 6 ? atoi(argv[6]) : 0,
                               argc > 7 ? SegmentModel::OBJECTS : SegmentModel::PEOPLE, 1.0f, &r);
        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (!st.isOk()) {
            printf("portrait failed: %s\n", st.getDescription().c_str());
            return 1;
        }
        void* p = mmap(nullptr, n, PROT_READ, MAP_SHARED, outFd, 0);
        FILE* f = fopen(argv[5], "wb");
        fwrite(p, 1, n, f);
        fclose(f);
        printf("portrait ok in %.2f s: subject %.3f%s\n", s, r.subject, r.depth ? ", depth" : "");
        return 0;
    }
    if (rgb.size() < size_t(w) * h * 3) {
        fprintf(stderr, "input too small\n");
        return 1;
    }
    Picture pic;
    pic.memory = ndk::ScopedFileDescriptor(memfd("in", size_t(w) * h * 3, rgb.data()));
    pic.width = w;
    pic.height = h;
    size_t outSize = op == "upscale" ? size_t(16) * w * h * 3
                     : op == "depth" ? size_t(IAi::DEPTH_SIZE) * IAi::DEPTH_SIZE * 4
                                     : size_t(IAi::SEGMENT_SIZE) * IAi::SEGMENT_SIZE * 4;
    int outFd = memfd("out", outSize, nullptr);
    ndk::ScopedFileDescriptor out(dup(outFd));
    auto t0 = std::chrono::steady_clock::now();
    ndk::ScopedAStatus st;
    if (op == "upscale")
        st = ai->upscale(pic, out, ndk::SharedRefBase::make<Progress>());
    else if (op == "depth")
        st = ai->depth(pic, out);
    else
        st = ai->segment(pic, op == "people" ? SegmentModel::PEOPLE : SegmentModel::OBJECTS, out);
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!st.isOk()) {
        printf("%s failed: %s\n", op.c_str(), st.getDescription().c_str());
        return 1;
    }
    void* p = mmap(nullptr, outSize, PROT_READ, MAP_SHARED, outFd, 0);
    FILE* f = fopen(argv[5], "wb");
    fwrite(p, 1, outSize, f);
    fclose(f);
    printf("%s ok in %.2f s -> %s (%zu bytes)\n", op.c_str(), s, argv[5], outSize);
    return 0;
}
