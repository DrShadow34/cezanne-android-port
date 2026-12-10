#define LOG_TAG "cezanne.camera.torch"

#include "Torch.h"

#include <log/log.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <string>

namespace cezanne::camera {

namespace {
const char* const kLeds[] = {
        "/sys/class/leds/white:flash-1/brightness",
        "/sys/class/leds/white:flash-2/brightness",
};
}  // namespace

Torch& Torch::get() {
    static Torch torch;
    return torch;
}

bool Torch::available() const {
    return access(kLeds[0], W_OK) == 0;
}

bool Torch::set(int level) {
    level = std::clamp(level, 0, kTorchMaxLevel);
    bool ok = true;
    for (const char* path : kLeds) {
        FILE* f = fopen(path, "we");
        if (!f) {
            ALOGE("%s: %m", path);
            ok = false;
            continue;
        }
        fprintf(f, "%d\n", level);
        if (fclose(f)) ok = false;
    }
    if (ok) mLevel = level;
    return ok;
}

}  // namespace cezanne::camera
