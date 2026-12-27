#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace artlet::media {

struct Hardware {
    bool avc_decode = false;
    bool avc_encode = false;
    bool hevc_decode = false;
    bool hevc_encode = false;
};

enum class PixelFormat { Rgba, I420, Nv12 };

struct Format {
    int width;
    int height;
    int fps = 30;
    int bitrate = 8'000'000;
    int key_interval = 10;  // seconds, zero requests all intra
    bool hevc = false;
};

struct Packet {
    std::vector<uint8_t> config;  // Annex B parameter sets, separate from access unit
    std::vector<uint8_t> data;
    bool key = false;
};

struct Picture {
    int width;
    int height;
    int64_t pts_us;
    std::vector<uint8_t> pixels;
};

bool trace_enabled();
const Hardware& hardware();

// One synchronous session per client. No GL context, VM or ADB dependency.
class Encoder {
public:
    static std::unique_ptr<Encoder> open(Format format);
    virtual ~Encoder() = default;
    virtual const char* name() const = 0;
    virtual bool encode(std::span<const uint8_t> input, PixelFormat pixel_format,
                        int width, int height, int stride, int64_t pts_us, Packet& packet) = 0;
};

class Decoder {
public:
    static std::unique_ptr<Decoder> open(bool hevc, std::span<const uint8_t> config);
    virtual ~Decoder() = default;
    virtual const char* name() const = 0;
    // Each packet is one Annex B or length-prefixed access unit. An empty packet drains delayed frames.
    virtual bool decode(std::span<const uint8_t> data, int64_t pts_us, PixelFormat output,
                        std::vector<Picture>& frames) = 0;
};

}  // namespace artlet::media
