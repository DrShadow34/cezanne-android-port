/*
 * The audio HAL's speech filter (ro.vendor.audio.primary.speech_filter, see
 * primary/Speech.cpp there) for cezanne, a call's uplink in frames of 10 ms,
 * mono 48 kHz: WebRTC's echo canceller (AEC3, with the modem's downlink as
 * reference; its high-pass filter, no noise suppression or gain control of
 * its own), then RNNoise. As the Arch port's call chain (cezanne-voice).
 * RNNoise delays by two frames.
 */
#include <stdint.h>

#include <audio_processing.h>

extern "C" {
#include "rnnoise.h"
}

#define FRAME 480
#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {

struct Filter {
    rtc::scoped_refptr<webrtc::AudioProcessing> apm;
    DenoiseState* rnnoise = nullptr;
    webrtc::StreamConfig config{48000, 1};
    bool referenced = false;  // the canceller only runs once it has heard the far end
    int16_t scratch[FRAME];
};

}  // namespace

EXPORT void* speech_filter_create(int rate) {
    if (rate != 48000 || rnnoise_get_frame_size() != FRAME) return nullptr;
    Filter* f = new Filter;
    f->rnnoise = rnnoise_create(nullptr);
    f->apm = webrtc::AudioProcessingBuilder().Create();
    if (f->apm != nullptr) {
        webrtc::AudioProcessing::Config config;
        config.echo_canceller.enabled = true;
        config.echo_canceller.mobile_mode = false;
        config.high_pass_filter.enabled = true;
        config.noise_suppression.enabled = false;
        config.gain_controller1.enabled = false;
        config.gain_controller2.enabled = false;
        f->apm->ApplyConfig(config);
    }
    return f;
}

// the far end's 10 ms, before the microphone's of the same time
EXPORT void speech_filter_reference(void* filter, const int16_t* samples, int count) {
    Filter* f = static_cast<Filter*>(filter);
    if (count != FRAME || f->apm == nullptr) return;
    f->apm->ProcessReverseStream(samples, f->config, f->config, f->scratch);
    f->referenced = true;
}

EXPORT void speech_filter_process(void* filter, int16_t* samples, int count) {
    Filter* f = static_cast<Filter*>(filter);
    float x[FRAME];

    if (count != FRAME) return;
    if (f->apm != nullptr && f->referenced)
        f->apm->ProcessStream(samples, f->config, f->config, samples);
    for (int i = 0; i < FRAME; i++) x[i] = samples[i];
    rnnoise_process_frame(f->rnnoise, x, x);
    for (int i = 0; i < FRAME; i++) {
        float v = x[i] < 0 ? x[i] - 0.5f : x[i] + 0.5f;
        samples[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : static_cast<int16_t>(v);
    }
}

EXPORT void speech_filter_destroy(void* filter) {
    Filter* f = static_cast<Filter*>(filter);
    rnnoise_destroy(f->rnnoise);
    delete f;
}
