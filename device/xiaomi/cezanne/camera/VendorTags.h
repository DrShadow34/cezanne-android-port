/*
 * The HAL's vendor tags: the raw burst ("true frame rate") controls and the
 * picture's look. Java names: "org.cezanne.burst.mode", "org.cezanne.isp.style" etc.
 */
#pragma once

#include <cstdint>

namespace cezanne::camera {

constexpr char kBurstSection[] = "org.cezanne.burst";
/* request, int32: 0 nothing, 1 capture a burst, 2 replay it into this stream's frames */
constexpr uint32_t kTagBurstMode = 0x80000000;
/* result, int32: CZCAM_BURST_* (0 idle, 1 capturing, 2 stored, 3 replaying) */
constexpr uint32_t kTagBurstState = 0x80000001;
/* result, int32[3]: frames stored, replayed, dropped (a budget full) */
constexpr uint32_t kTagBurstFrames = 0x80000002;
/* result, int32: how long a burst can be in this session, ms (its remaining time while
 * one is captured) */
constexpr uint32_t kTagBurstCapacityMs = 0x80000003;
constexpr uint32_t kTagBurstEnd = 0x80000004;

enum { kBurstNone = 0, kBurstCapture = 1, kBurstReplay = 2 };

/*
 * The look, requests, int32 each, kept until changed (absent: as it is):
 * style 0 natural, 1 vivid, 2 classic, 3 monochrome; tone / denoise / sharpen
 * 0 off, 1 on: the ISP's local tone mapping, noise reduction and sharpening.
 */
constexpr char kIspSection[] = "org.cezanne.isp";
constexpr uint32_t kTagIspStyle = 0x80010000;
constexpr uint32_t kTagIspTone = 0x80010001;
constexpr uint32_t kTagIspDenoise = 0x80010002;
constexpr uint32_t kTagIspSharpen = 0x80010003;
/*
 * A session key, int32 0 / 1: the sensor's "2x" mode (the middle of its
 * full-resolution frame, 15.6 fps) for a session without a video encoder;
 * the crop regions stay in the active array's terms, clamped to that middle.
 */
constexpr uint32_t kTagIspZoom2 = 0x80010004;
constexpr uint32_t kTagIspEnd = 0x80010005;

/* the metadata library of this process learns the tags' types */
void registerVendorTags();

}  // namespace cezanne::camera
