/*
 * The two flash LEDs on the MT6360 (leds-mt6360: white:flash-1/-2) in
 * torch mode: brightness 0..15 each. Shared by the torch API and the
 * FLASH_MODE_TORCH request setting.
 */
#pragma once

namespace cezanne::camera {

constexpr int kTorchMaxLevel = 15;
constexpr int kTorchDefaultLevel = 8;

class Torch {
  public:
    static Torch& get();
    bool available() const;
    /* level 0 = off */
    bool set(int level);
    int level() const { return mLevel; }

  private:
    int mLevel = 0;
};

}  // namespace cezanne::camera
