#include "audio/pcm.hpp"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_error.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace artlet::audio {
namespace {

bool ensure_sdl_audio_init() {
    static std::once_flag init;
    static bool ready = false;
    std::call_once(init, [] { ready = SDL_InitSubSystem(SDL_INIT_AUDIO); });
    return ready;
}

SDL_AudioSpec make_spec(int rate, int channels, Format format) {
    SDL_AudioSpec spec{};
    spec.freq = rate;
    spec.channels = channels;
    switch (format) {
        case Format::U8: spec.format = SDL_AUDIO_U8; break;
        case Format::S16: spec.format = SDL_AUDIO_S16LE; break;
        case Format::S32: spec.format = SDL_AUDIO_S32LE; break;
        case Format::Float: spec.format = SDL_AUDIO_F32LE; break;
    }
    return spec;
}

// SDL event watches can run on a device thread. Only publish the removal
// here. Guest error callbacks run on the owning stream's worker.
class Device {
    const SDL_AudioDeviceID id_;
    std::atomic<bool> connected_{true};
    bool watching_;
    static bool SDLCALL watch(void* context, SDL_Event* event) {
        auto& self = *static_cast<Device*>(context);
        if (event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED && event->adevice.which == self.id_)
            self.connected_.store(false);
        return true;
    }
public:
    explicit Device(SDL_AudioStream* stream) : id_(SDL_GetAudioStreamDevice(stream)),
                                              watching_(SDL_AddEventWatch(watch, this)) {}
    ~Device() { if (watching_) SDL_RemoveEventWatch(watch, this); }
    bool connected() const { return connected_.load(); }
    void enable(bool on) {
        if (!(on ? SDL_ResumeAudioDevice(id_) : SDL_PauseAudioDevice(id_)))
            connected_.store(false);
    }
    DeviceSpec spec() const {
        SDL_AudioSpec spec{};
        int frames = 0;
        if (!SDL_GetAudioDeviceFormat(id_, &spec, &frames)) return {};
        Format format = Format::U8;
        if (SDL_AUDIO_ISFLOAT(spec.format)) format = Format::Float;
        else if (SDL_AUDIO_BITSIZE(spec.format) == 16) format = Format::S16;
        else if (SDL_AUDIO_BITSIZE(spec.format) == 32) format = Format::S32;
        return {spec.freq, spec.channels, format, frames};
    }
};

class SdlOutput final : public Output {
    SDL_AudioStream* stream_;
    Device device_;
    std::atomic<uint64_t> mixed_{0}, audible_{0};
    uint64_t submitted_ = 0, next_report_ = 1;
    const uint8_t silence_;
    bool signal_ = false;
    bool trace_ = std::getenv("ARTLET_TRACE_AUDIO") != nullptr;

    static void SDLCALL inspect(void* context, const SDL_AudioSpec*, float* samples, int bytes) {
        auto& out = *static_cast<SdlOutput*>(context);
        int count = bytes / int(sizeof(float));
        int audible = 0;
        for (int i = 0; i < count; ++i)
            audible += std::abs(samples[i]) > 0.0001f;
        out.mixed_.fetch_add(count, std::memory_order_relaxed);
        out.audible_.fetch_add(audible, std::memory_order_relaxed);
    }
    void report() const {
        std::fprintf(stderr, "[Artlet][Audio] submittedBytes=%llu queuedBytes=%d mixedSamples=%llu nonSilentSamples=%llu inputSignal=%d\n",
            (unsigned long long)submitted_, queued(), (unsigned long long)mixed_.load(),
            (unsigned long long)audible_.load(), signal_);
    }
public:
    SdlOutput(SDL_AudioStream* stream, Format format)
        : stream_(stream), device_(stream), silence_(format == Format::U8 ? 128 : 0) {
        if (trace_) SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(stream_), inspect, this);
    }
    ~SdlOutput() override {
        if (trace_) {
            SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(stream_), nullptr, nullptr);
            report();
        }
        SDL_DestroyAudioStream(stream_);
    }
    bool put(const void* data, int bytes) override {
        if (!SDL_PutAudioStreamData(stream_, data, bytes)) return false;
        if (trace_) {
            // Distinguish an all-silent source from a muted mixer without
            // retaining samples. No scan on the normal playback path.
            if (!signal_) {
                auto* begin = static_cast<const uint8_t*>(data);
                signal_ = std::any_of(begin, begin + bytes, [this](uint8_t b) { return b != silence_; });
            }
            submitted_ += bytes;
            if (submitted_ >= next_report_) {
                report();
                next_report_ += 192000;
            }
        }
        return true;
    }
    int queued() const override { return SDL_GetAudioStreamQueued(stream_); }
    bool drain() override { return SDL_FlushAudioStream(stream_); }
    void clear() override { SDL_ClearAudioStream(stream_); }
    DeviceSpec device() const override { return device_.spec(); }
    bool connected() const override { return device_.connected(); }
    void play(bool enabled) override { device_.enable(enabled); }
    bool speed(float ratio) override { return SDL_SetAudioStreamFrequencyRatio(stream_, ratio); }
    void gain(float value) override { SDL_SetAudioStreamGain(stream_, std::clamp(value, 0.f, 1.f)); }
};

class SdlInput final : public Input {
    SDL_AudioStream* stream_;
    Device device_;
public:
    explicit SdlInput(SDL_AudioStream* stream) : stream_(stream), device_(stream) {}
    ~SdlInput() override { SDL_DestroyAudioStream(stream_); }
    int read(void* data, int bytes) override {
        return SDL_GetAudioStreamData(stream_, data, bytes);
    }
    int available() const override { return SDL_GetAudioStreamAvailable(stream_); }
    void clear() override { SDL_ClearAudioStream(stream_); }
    DeviceSpec device() const override { return device_.spec(); }
    bool connected() const override { return device_.connected(); }
    void record(bool enabled) override { device_.enable(enabled); }
};

Output* create_output(int rate, int channels, Format format) {
    // SDL starts device streams paused and converts to the device format.
    const bool ready = ensure_sdl_audio_init();
    SDL_AudioSpec spec = make_spec(rate, channels, format);
    auto* stream = ready ? SDL_OpenAudioDeviceStream(
            SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr) : nullptr;
    if (!stream) {
        std::fprintf(stderr, "[Artlet][Audio] cannot open playback device: %s\n", SDL_GetError());
        return nullptr;
    }
    if (std::getenv("ARTLET_TRACE_AUDIO"))
        std::fprintf(stderr, "[Artlet][Audio] output driver=%s rate=%d channels=%d bits=%d\n",
            SDL_GetCurrentAudioDriver(), rate, channels, SDL_AUDIO_BITSIZE(spec.format));
    return new SdlOutput(stream, format);
}

Input* create_input(int rate, int channels, Format format) {
    const bool ready = ensure_sdl_audio_init();
    SDL_AudioSpec spec = make_spec(rate, channels, format);
    auto* stream = ready ? SDL_OpenAudioDeviceStream(
            SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, nullptr, nullptr) : nullptr;
    if (!stream) {
        std::fprintf(stderr, "[Artlet][Audio] cannot open capture device: %s\n", SDL_GetError());
        return nullptr;
    }
    if (std::getenv("ARTLET_TRACE_AUDIO"))
        std::fprintf(stderr, "[Artlet][Audio] input driver=%s rate=%d channels=%d bits=%d\n",
            SDL_GetCurrentAudioDriver(), rate, channels, SDL_AUDIO_BITSIZE(spec.format));
    return new SdlInput(stream);
}
} // namespace

SdlAudio::SdlAudio(bool headless) {
    auto* mode = std::getenv("ARTLET_AUDIO");
    const bool automatic = !mode || !*mode || std::strcmp(mode, "auto") == 0;
    if (automatic ? !headless : std::strcmp(mode, "sdl") == 0) {
        factory = create_output;
        input_factory = create_input;
    }
}
SdlAudio::~SdlAudio() {
    factory = nullptr;
    input_factory = nullptr;
    SDL_Quit();
}
} // namespace artlet::audio
