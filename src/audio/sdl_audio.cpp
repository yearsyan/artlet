#include "audio/pcm.hpp"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_error.h>
#include <algorithm>
#include <array>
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
    std::atomic<int> stream_type_{Music};
    std::atomic<float> player_gain_{1.f};
    std::atomic<bool> primed_{false};
    std::atomic<int> underruns_{0};
    // Only the SDL mixer thread pulls from this stream and runs postmix.
    float previous_gain_ = -1.f;
    bool short_read_ = false;
    std::array<float, 8> tail_{};
    int tail_channels_ = 0;
    std::atomic<uint64_t> mixed_{0}, audible_{0};
    uint64_t submitted_ = 0, next_report_ = 1;
    const uint8_t silence_;
    bool signal_ = false;
    bool trace_ = std::getenv("ARTLET_TRACE_AUDIO") != nullptr;

    float gain_target() const {
        int type = stream_type_.load(std::memory_order_relaxed);
        return player_gain_.load(std::memory_order_relaxed) *
               stream_gains[type].load(std::memory_order_relaxed);
    }

    static void SDLCALL demand(void* context, SDL_AudioStream*, int additional, int total) {
        auto& out = *static_cast<SdlOutput*>(context);
        out.short_read_ = total > 0 && additional > 0;
    }

    void finish_period(const SDL_AudioSpec& spec, float* samples, int count, int valid) {
        const int channels = spec.channels;
        if (valid == count) {
            tail_channels_ = channels <= int(tail_.size()) ? channels : 0;
            if (tail_channels_) std::copy_n(samples + count - channels, channels, tail_.data());
            primed_.store(true, std::memory_order_relaxed);
            return;
        }
        // SDL pads a short pull with silence. Smooth the edge inside that
        // padding only, without inserting frames or advancing the track clock.
        const bool first = primed_.exchange(false, std::memory_order_relaxed);
        if (first) underruns_.fetch_add(1, std::memory_order_relaxed);
        const float* last = valid ? samples + valid - channels :
                            first && tail_channels_ == channels ? tail_.data() : nullptr;
        if (last && previous_gain_ > 0.f) {
            const int fade = std::min((count - valid) / channels, spec.freq / 500);
            for (int i = 1; i <= fade; ++i) {
                const float gain = 1.f - float(i) / fade;
                for (int ch = 0; ch < channels; ++ch) samples[valid++] = last[ch] * gain;
            }
        }
        previous_gain_ = 0.f; // ramp up when data resumes
    }

    // SDL_OpenAudioDeviceStream gives each output a separate logical device.
    // Apply changes at playback time, including to already buffered samples.
    static void SDLCALL mix(void* context, const SDL_AudioSpec* spec, float* samples, int bytes) {
        auto& out = *static_cast<SdlOutput*>(context);
        const int count = bytes / int(sizeof(float));
        if (spec->channels <= 0 || count < spec->channels) return;
        int valid = count;
        if (out.short_read_) {
            // SDL's input deficit is approximate when resampling. Verify
            // actual trailing silence and preserve whole interleaved frames.
            while (valid && samples[valid - 1] == 0.f) --valid;
            valid += (count - valid) % spec->channels;
        }
        const float target = out.gain_target();
        int pos = 0;
        if (out.previous_gain_ >= 0.f && out.previous_gain_ != target) {
            // Ramp over at most 4 ms. Keep channels of each frame together.
            const int frames = std::min(valid / spec->channels, std::max(1, spec->freq / 250));
            for (int i = 1; i <= frames; ++i) {
                const float gain = std::lerp(out.previous_gain_, target, float(i) / frames);
                for (int ch = 0; ch < spec->channels; ++ch) samples[pos++] *= gain;
            }
        }
        out.previous_gain_ = target;
        if (target == 0.f) {
            std::fill(samples + pos, samples + valid, 0.f);
        } else if (target != 1.f) {
            for (; pos < valid; ++pos) samples[pos] *= target;
        }
        out.finish_period(*spec, samples, count, valid);
        if (!out.trace_) return;
        int audible = 0;
        for (int i = 0; i < count; ++i)
            audible += std::abs(samples[i]) > 0.0001f;
        out.mixed_.fetch_add(count, std::memory_order_relaxed);
        out.audible_.fetch_add(audible, std::memory_order_relaxed);
    }
    void report() const {
        std::fprintf(stderr, "[Artlet][Audio] submittedBytes=%llu queuedBytes=%d mixedSamples=%llu "
                     "nonSilentSamples=%llu inputSignal=%d gain=%.4f underruns=%d\n",
            (unsigned long long)submitted_, queued(), (unsigned long long)mixed_.load(),
            (unsigned long long)audible_.load(), signal_, gain_target(), underruns());
    }
public:
    SdlOutput(SDL_AudioStream* stream, Format format)
        : stream_(stream), device_(stream), silence_(format == Format::U8 ? 128 : 0) {}
    bool attach() {
        return SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(stream_), mix, this) &&
               SDL_SetAudioStreamGetCallback(stream_, demand, this);
    }
    ~SdlOutput() override {
        // Do not let a queued tail play at full volume after detaching mix.
        device_.enable(false);
        SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(stream_), nullptr, nullptr);
        SDL_SetAudioStreamGetCallback(stream_, nullptr, nullptr);
        if (trace_) report();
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
    void clear() override {
        SDL_ClearAudioStream(stream_);
        primed_.store(false, std::memory_order_relaxed);
    }
    DeviceSpec device() const override { return device_.spec(); }
    bool connected() const override { return device_.connected(); }
    void play(bool enabled) override { device_.enable(enabled); }
    bool speed(float ratio) override { return SDL_SetAudioStreamFrequencyRatio(stream_, ratio); }
    void set_stream_type(int stream) override {
        stream_type_.store(stream >= 0 && stream < StreamCount ? stream : Music, std::memory_order_relaxed);
    }
    void gain(float value) override {
        player_gain_.store(std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0.f, std::memory_order_relaxed);
    }
    int underruns() const override { return underruns_.load(std::memory_order_relaxed); }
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
    auto output = std::make_unique<SdlOutput>(stream, format);
    if (!output->attach()) {
        std::fprintf(stderr, "[Artlet][Audio] cannot configure playback: %s\n", SDL_GetError());
        return nullptr;
    }
    return output.release();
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
        for (auto& gain : stream_gains) gain.store(1.f, std::memory_order_relaxed);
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
