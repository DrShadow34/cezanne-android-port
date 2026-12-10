/*
 * Lights HAL for the notification LED: the AW2015 RGB LED "rgb:status" (Linux
 * multicolor LED class: multi_intensity "r g b", then brightness), blinking
 * through the pattern trigger (ledtrig-pattern, in modules.load).
 * Notifications, battery and attention share it: attention wins over
 * notifications, notifications over battery. The backlight is not here:
 * drm_hwcomposer sets it for SurfaceFlinger.
 *
 * That LED is behind the left edge of the pop-up camera; a second AW2015,
 * "rgb:indicator", is behind its right edge. Both come on as the camera
 * comes up, are lit while it is up and fade out as it goes down
 * (cezanne-popupd says so in vendor.cezanne.popup.move); then the left one
 * is the notification light again. Settings (the CezanneParts app writes
 * them): persist.cezanne.popup.lights (0 = none), .style (fade:
 * steady, breathing, rainbow: the hues in turn, wave: from one light to the
 * other) and .color (RRGGBB).
 *
 * The left LED's full scale is its IMAX range (3.19 mA, for the pop-up
 * lights); as the notification light it runs at the vendor's 0.375 mA.
 */
#include <aidl/android/hardware/light/BnLights.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <android-base/thread_annotations.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>

using ::aidl::android::hardware::light::BnLights;
using ::aidl::android::hardware::light::FlashMode;
using ::aidl::android::hardware::light::HwLight;
using ::aidl::android::hardware::light::HwLightState;
using ::aidl::android::hardware::light::LightType;
using ::android::base::StringPrintf;
using ::android::base::WriteStringToFile;

namespace {

const std::string kLed = "/sys/class/leds/rgb:status/";
const std::string kPopupLed = "/sys/class/leds/rgb:indicator/";
constexpr const char* kPopupMove = "vendor.cezanne.popup.move";
constexpr const char* kPopupLights = "persist.cezanne.popup.lights";
constexpr const char* kPopupStyle = "persist.cezanne.popup.style";
constexpr const char* kPopupColor = "persist.cezanne.popup.color";
// the lights come on over kPopupInMs and go off over kPopupOutMs, the level cubed for the
// eye; a frame every kPopupFrameMs
constexpr int kPopupInMs = 1000, kPopupOutMs = 800, kPopupFrameMs = 33;
// the notification light's level: 0.375 mA of the 3.19 mA full scale
constexpr int kStatusLevel = 30;

// light id = index, highest priority first
constexpr LightType kTypes[] = {LightType::ATTENTION, LightType::NOTIFICATIONS,
                                LightType::BATTERY};

void writeLed(const std::string& file, const std::string& value, const std::string& led = kLed) {
    if (!WriteStringToFile(value, led + file)) {
        PLOG(ERROR) << "Writing \"" << value << "\" to " << led << file;
    }
}

class Lights : public BnLights {
  public:
    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override {
        if (id < 0 || id >= static_cast<int32_t>(std::size(kTypes))) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        std::lock_guard lock(mMutex);
        mStates[id] = state;
        update();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getLights(std::vector<HwLight>* lights) override {
        for (int32_t i = 0; i < static_cast<int32_t>(std::size(kTypes)); i++) {
            lights->push_back({.id = i, .ordinal = 0, .type = kTypes[i]});
        }
        return ndk::ScopedAStatus::ok();
    }

    // the pop-up camera's moves: every change of the property
    void watchPopup() {
        bool existed = !::android::base::GetProperty(kPopupMove, "").empty();
        ::android::base::WaitForPropertyCreation(kPopupMove);
        const prop_info* pi = __system_property_find(kPopupMove);
        if (pi == nullptr) return;
        uint32_t serial = 0;
        __system_property_wait(pi, 0, &serial, nullptr);  // the serial as it is
        bool moved = !existed;
        for (;;) {
            if (!moved) __system_property_wait(pi, serial, &serial, nullptr);
            moved = false;
            if (!::android::base::StartsWith(::android::base::GetProperty(kPopupMove, ""), "up") ||
                !::android::base::GetBoolProperty(kPopupLights, true)) {
                continue;
            }
            popupLights(pi, &serial);
        }
    }

  private:
    struct Rgb {
        float r, g, b;
    };

    static Rgb hue(float h) {  // 0..1, full saturation
        h = (h - std::floor(h)) * 6.0f;
        float x = 1.0f - std::fabs(std::fmod(h, 2.0f) - 1.0f);
        switch (static_cast<int>(h)) {
            case 0: return {1, x, 0};
            case 1: return {x, 1, 0};
            case 2: return {0, 1, x};
            case 3: return {0, x, 1};
            case 4: return {x, 0, 1};
            default: return {1, 0, x};
        }
    }

    // colour at its brightest in multi_intensity, the level in brightness (the driver
    // dims with current and PWM duty together)
    void popupLed(const std::string& led, Rgb c, float level) REQUIRES(mMutex) {
        float top = std::max({c.r, c.g, c.b, 0.001f});
        writeLed("multi_intensity",
                 StringPrintf("%d %d %d", static_cast<int>(255 * c.r / top),
                              static_cast<int>(255 * c.g / top), static_cast<int>(255 * c.b / top)),
                 led);
        level = std::clamp(level * top, 0.0f, 1.0f);
        writeLed("brightness", std::to_string(static_cast<int>(std::lround(255 * level))), led);
    }

    // The camera is up: the lights in the chosen style until its next move (down), then
    // out. Frames are timed by the wait for that move.
    void popupLights(const prop_info* pi, uint32_t* serial) {
        const std::string style = ::android::base::GetProperty(kPopupStyle, "fade");
        uint32_t color = 0;
        if (!::android::base::ParseUint("0x" + ::android::base::GetProperty(kPopupColor, "00A0FF"),
                                        &color) ||
            !(color & 0xffffff)) {
            color = 0x00a0ff;
        }
        const Rgb base = {((color >> 16) & 0xff) / 255.0f, ((color >> 8) & 0xff) / 255.0f,
                          (color & 0xff) / 255.0f};
        {
            std::lock_guard lock(mMutex);
            mPopup = true;
            for (const auto& led : {kLed, kPopupLed}) {
                writeLed("trigger", "none", led);
                writeLed("brightness", "0", led);
            }
        }
        const auto start = std::chrono::steady_clock::now();
        auto seconds = [&start] {
            return std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
        };
        const timespec frame = {0, kPopupFrameMs * 1000000L};
        float out = -1;  // seconds() when the camera started down
        Rgb left = base, right = base;
        float leftLevel = 0, rightLevel = 0;
        for (;;) {
            const float t = seconds();
            float gain;
            if (out < 0) {
                gain = std::min(1.0f, t * 1000 / kPopupInMs);
            } else {
                gain = 1.0f - (t - out) * 1000 / kPopupOutMs;
                if (gain <= 0) break;
            }
            gain = gain * gain * gain;
            leftLevel = rightLevel = 1;
            if (style == "breathing") {
                // down to a quarter and back, 2.4 s; from the top as the lights come on
                leftLevel = rightLevel = 0.625f + 0.375f * std::cos(t * 2 * M_PI / 2.4f);
            } else if (style == "rainbow") {
                left = hue(t / 5.0f);
                right = hue(t / 5.0f + 0.5f);
            } else if (style == "wave") {
                // from one light to the other and back, 1.6 s
                float w = 0.5f + 0.5f * std::cos(t * 2 * M_PI / 1.6f);
                leftLevel = 0.08f + 0.92f * w;
                rightLevel = 0.08f + 0.92f * (1 - w);
            }
            {
                std::lock_guard lock(mMutex);
                popupLed(kLed, left, gain * leftLevel);
                popupLed(kPopupLed, right, gain * rightLevel);
            }
            if (out < 0) {
                if (__system_property_wait(pi, *serial, serial, &frame) &&
                    !::android::base::StartsWith(::android::base::GetProperty(kPopupMove, ""),
                                                 "up")) {
                    out = seconds();
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(kPopupFrameMs));
            }
        }
        std::lock_guard lock(mMutex);
        mPopup = false;
        writeLed("brightness", "0", kPopupLed);
        update();
    }

    void update() REQUIRES(mMutex) {
        if (mPopup) return;  // applied when the animation is over
        const HwLightState* state = nullptr;
        for (const auto& s : mStates) {
            if (s.color & 0xffffff) {
                state = &s;
                break;
            }
        }
        writeLed("trigger", "none");  // also turns the LED off
        if (state == nullptr) {
            writeLed("brightness", "0");
            return;
        }
        // alpha scales the colour (Lineage's LED brightness); 0 means unset
        uint32_t color = static_cast<uint32_t>(state->color);
        uint32_t alpha = color >> 24 ? color >> 24 : 0xff;
        auto channel = [&](int shift) { return ((color >> shift) & 0xff) * alpha / 0xff; };
        writeLed("multi_intensity",
                 StringPrintf("%u %u %u", channel(16), channel(8), channel(0)));
        if (state->flashMode == FlashMode::TIMED && state->flashOnMs > 0 &&
            state->flashOffMs > 0) {
            // on for flashOnMs, jump to off, off for flashOffMs, jump back
            writeLed("trigger", "pattern");
            writeLed("pattern", StringPrintf("%d %d %d 0 0 %d 0 0", kStatusLevel, state->flashOnMs,
                                             kStatusLevel, state->flashOffMs));
        } else {
            writeLed("brightness", std::to_string(kStatusLevel));
        }
    }

    std::mutex mMutex;
    HwLightState mStates[std::size(kTypes)] GUARDED_BY(mMutex);
    bool mPopup GUARDED_BY(mMutex) = false;
};

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto lights = ndk::SharedRefBase::make<Lights>();
    const std::string instance = std::string(Lights::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(lights->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);
    std::thread([lights] { lights->watchPopup(); }).detach();
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // should not reach
}
