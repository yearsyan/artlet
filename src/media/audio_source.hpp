#pragma once

#include "media/audio_decoder.hpp"

#include <array>
#include <cstddef>
#include <span>
#include <vector>

namespace artlet::audio {

// An independent cursor over an already authorized descriptor. No path or URL
// is passed to a codec, and probing or seeking never changes the caller's fd.
struct Slice {
    int fd;
    int64_t start, size, pos = 0;
    int64_t read_at(int64_t offset, void* data, size_t bytes) const;
    int64_t read(void* data, size_t bytes);
    bool seek(int64_t offset, int whence);
};

// minimp4 probes individual bytes and ADTS probes a header per frame.
// Amortize those reads without ever reading beyond the authorized slice.
struct BufferedSlice : Slice {
    explicit BufferedSlice(Slice f) : Slice(f) {}
    bool copy(int64_t offset, void* dst, size_t bytes);
private:
    std::array<uint8_t, 32768> window_;
    int64_t begin_ = 0, end_ = 0;
};

using Bytes = std::span<const uint8_t>;

// All backends produce interleaved float at the source rate. The shared adapter
// handles PCM format, channel mixing, resampling, partial reads and drain.
struct Source {
    int rate = 0, channels = 0;
    uint32_t duration = UINT32_MAX;
    virtual ~Source() = default;
    virtual bool push(Bytes, bool) { return false; }
    virtual bool seek(uint32_t ms) { return false; }
    virtual int pull(float* dst, int capacity) = 0;
    void set_frames(int64_t frames);
};

struct Aac {
    virtual ~Aac() = default;
    virtual bool decode(Bytes packet, std::vector<float>& samples) = 0;
    int rate = 0, channels = 0;
};

std::unique_ptr<Aac> make_aac(Bytes config, int rate, int channels);
std::unique_ptr<Source> open_adts(Slice file);
std::unique_ptr<Source> open_platform(Slice file, Bytes prefix);
std::unique_ptr<Source> open_ogg(Slice file);
std::unique_ptr<Source> open_webm(Slice file);

} // namespace artlet::audio
