#pragma once

#include "audio/pcm.hpp"

namespace artlet::audio {

// Only a borrowed, seekable slice. No filenames, URLs or external references
// cross into the demuxer. The caller keeps fd open throughout the session.
class Decoder {
public:
    virtual ~Decoder() = default;
    static std::unique_ptr<Decoder> open(int fd, int64_t start, int64_t length,
                                         int rate, int channels, Format format);
    // An ADTS decoder accepts exactly one complete AAC frame at a time.
    // read() requests the next frame via NeedInput. An empty push marks EOS.
    static constexpr int NeedInput = -2;
    static std::unique_ptr<Decoder> adts(int rate, int channels, Format format);
    virtual bool push(const uint8_t* data, int size) = 0;
    virtual uint32_t duration_ms() const = 0; // UINT32_MAX if unknown
    virtual bool seek(uint32_t ms) = 0;
    // Interleaved PCM. Zero at EOF, negative on failure.
    virtual int read(uint8_t* dst, int frames) = 0;
};

} // namespace artlet::audio
