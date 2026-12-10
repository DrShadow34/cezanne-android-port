/*
 * cezanne-face-test [seconds] [template file]: the front camera and the
 * engine without the HAL. Prints what it sees per frame; with a file, the
 * first good face is written to it if it does not exist, else every face is
 * compared with it.
 */
#define LOG_TAG "cezanne-face"

#include <android-base/file.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "Camera.h"
#include "Engine.h"

using namespace cezanne::face;

int main(int argc, char** argv) {
    const int seconds = argc > 1 ? atoi(argv[1]) : 5;
    const char* file = argc > 2 ? argv[2] : nullptr;
    Engine engine;
    if (!engine.init("/vendor/etc/cezanne-face")) {
        fprintf(stderr, "engine failed\n");
        return 1;
    }
    Embedding ref{};
    bool haveRef = false;
    std::string data;
    if (file && android::base::ReadFileToString(file, &data) && data.size() == sizeof(ref)) {
        memcpy(ref.data(), data.data(), sizeof(ref));
        haveRef = true;
    }

    std::mutex lock;
    int frames = 0;
    Camera camera;
    auto t0 = std::chrono::steady_clock::now();
    bool ok = camera.start(nullptr, [&](const uint8_t* rgb, int w, int h) {
        std::lock_guard<std::mutex> g(lock);
        auto a = std::chrono::steady_clock::now();
        auto faces = engine.detect(rgb, w, h);
        auto b = std::chrono::steady_clock::now();
        long ms = std::chrono::duration_cast<std::chrono::milliseconds>(a - t0).count();
        long dms = std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
        frames++;
        if (faces.empty()) {
            printf("%5ld ms  %dx%d  no face (detect %ld ms)\n", ms, w, h, dms);
            return;
        }
        const Box& f = faces[0];
        Embedding e;
        bool got = engine.embed(rgb, w, h, f, &e);
        auto c = std::chrono::steady_clock::now();
        long ems = std::chrono::duration_cast<std::chrono::milliseconds>(c - b).count();
        printf("%5ld ms  %dx%d  %zu face(s): %.0f,%.0f %.0fx%.0f score %.2f (detect %ld ms, embed %ld ms)",
               ms, w, h, faces.size(), f.x, f.y, f.w, f.h, f.score, dms, ems);
        if (got && haveRef) printf("  cosine %.3f", Engine::cosine(ref, e));
        float liveScore = 0;
        auto d0 = std::chrono::steady_clock::now();
        if (engine.live(rgb, w, h, f, &liveScore))
            printf("  live %.3f (%ld ms)", liveScore,
                   (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - d0).count());
        if (got && file && !haveRef) {
            std::string out(reinterpret_cast<const char*>(e.data()), sizeof(e));
            if (android::base::WriteStringToFile(out, file)) {
                ref = e;
                haveRef = true;
                printf("  saved");
            }
        }
        printf("\n");
        fflush(stdout);
    });
    if (!ok) {
        fprintf(stderr, "camera failed\n");
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    camera.stop();
    printf("%d frames\n", frames);
    return 0;
}
