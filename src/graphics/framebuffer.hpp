#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "artlet/runtime_api.h"
#include "platform/pal.hpp"

namespace artlet::gfx {

struct RgbaColor {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a = 255;
};

// Shared-memory-backed RGBA8888 frame buffer.
// Serves both CPU rasterization and zero-copy IPC snapshots via memfd.
class FrameBuffer {
public:
    FrameBuffer() = default;

    bool allocate(uint32_t width, uint32_t height, std::string* error = nullptr);

    bool valid() const { return shm_.valid(); }
    uint32_t width() const { return desc_.width; }
    uint32_t height() const { return desc_.height; }
    uint32_t stride() const { return desc_.stride; }
    size_t byte_size() const { return shm_.size(); }
    int shm_fd() const { return shm_.fd(); }
    const artlet_buffer_desc_t& descriptor() const { return desc_; }

    uint8_t* pixels() { return shm_.data(); }
    const uint8_t* pixels() const { return shm_.data(); }

    void clear(RgbaColor color);
    void fill_rect(int32_t x, int32_t y, int32_t w, int32_t h, RgbaColor color);
    void draw_rect_border(int32_t x, int32_t y, int32_t w, int32_t h, int32_t thickness, RgbaColor color);
    void draw_text(int32_t x, int32_t y, int32_t scale, const std::string& text, RgbaColor color);

private:
    artlet_buffer_desc_t desc_{};
    pal::SharedMemory shm_;
};

// Pure C++20 zero-dependency PNG encoder/writer (uncompressed DEFLATE blocks, 100% valid PNG).
bool encode_png_rgba(uint32_t width,
                     uint32_t height,
                     uint32_t stride_bytes,
                     const uint8_t* rgba_pixels,
                     std::vector<uint8_t>* out_png,
                     std::string* error = nullptr);

bool write_png_rgba(const std::filesystem::path& path,
                    uint32_t width,
                    uint32_t height,
                    uint32_t stride_bytes,
                    const uint8_t* rgba_pixels,
                    std::string* error = nullptr);

}  // namespace artlet::gfx
