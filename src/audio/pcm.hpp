#pragma once
#include <cstdint>
#include <cstring>
#include <memory>

namespace artlet::audio {
// Shared by Java AudioTrack/AudioRecord and guest OpenSL/AAudio adapters.
// Keep SDL on the executable side: the native bridge must not load another SDL instance.
enum class Format { U8, S16, S32, Float };

// SDL's signed 32-bit format uses the full dynamic range. Preserve the high
// 24 bits and do byte copies so unaligned buffers work on either guest ABI.
inline void unpack24(uint8_t* dst, const uint8_t* src, size_t samples) {
    for (size_t i = 0; i < samples; ++i, dst += 4, src += 3) {
        dst[0] = 0;
        std::memcpy(dst + 1, src, 3);
    }
}
inline void pack24(uint8_t* dst, const uint8_t* src, size_t samples) {
    for (size_t i = 0; i < samples; ++i, dst += 3, src += 4)
        std::memcpy(dst, src + 1, 3);
}

struct DeviceSpec {
    int rate;
    int channels;
    Format format;
    int burst_frames;
};

class Endpoint {
public:
    virtual ~Endpoint() = default;
    virtual DeviceSpec device() const = 0;
    virtual bool connected() const = 0;
};

class Output : public Endpoint {
public:
    virtual ~Output() = default;
    virtual bool put(const void* data, int bytes) = 0;
    virtual int queued() const = 0;
    // Finish resampling a finite tail without discarding queued samples.
    virtual bool drain() { return true; }
    virtual void clear() = 0;
    virtual void play(bool enabled) = 0;
    virtual void gain(float value) = 0;
    virtual bool speed(float ratio) { return ratio == 1.0f; }
};

class Input : public Endpoint {
public:
    virtual ~Input() = default;
    virtual int read(void* data, int bytes) = 0;
    virtual int available() const = 0;
    virtual void clear() = 0;
    virtual void record(bool enabled) = 0;
};

using Factory = Output* (*)(int rate, int channels, Format format);
using InputFactory = Input* (*)(int rate, int channels, Format format);

inline Factory factory = nullptr;
inline InputFactory input_factory = nullptr;

inline std::unique_ptr<Output> open(int rate, int channels, Format format) {
    return std::unique_ptr<Output>(factory ? factory(rate, channels, format) : nullptr);
}

inline std::unique_ptr<Input> open_input(int rate, int channels, Format format) {
    return std::unique_ptr<Input>(input_factory ? input_factory(rate, channels, format) : nullptr);
}

class SdlAudio {
public:
    explicit SdlAudio(bool headless);
    ~SdlAudio();
    SdlAudio(const SdlAudio&) = delete;
    SdlAudio& operator=(const SdlAudio&) = delete;
};
} // namespace artlet::audio
