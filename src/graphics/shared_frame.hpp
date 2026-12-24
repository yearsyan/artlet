#pragma once

#include "graphics/hardware_buffer.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace artlet::gfx {

// Android N32 bitmap byte order is selected when Skia is built. Work
// in complete 32-bit pixels so that swapping red and blue doesn't generate
// scattered byte stores. A mixed-alpha frame requires Android getPixels.
inline bool normalize_opaque_pixels(uint8_t* dst, size_t count, bool bgra) {
    uint32_t mask = 0xffffffffu;
    for (size_t i = 0; i < count; ++i) {
        uint32_t pixel;
        std::memcpy(&pixel, dst + i * 4, sizeof(pixel));
        mask &= pixel;
        if (bgra) {
            pixel = (pixel & 0xff00ff00u) | ((pixel & 0xffu) << 16) | ((pixel >> 16) & 0xffu);
            std::memcpy(dst + i * 4, &pixel, sizeof(pixel));
        }
    }
    return (mask >> 24) == 255;
}

// A writer checks out a buffer. Only the last reader can return it. The
// pool can disappear before SDL or a snapshot finishes reading a frame.
class PixelPool {
    using Bytes = std::vector<uint8_t>;
    struct State {
        std::mutex mu;
        std::vector<std::unique_ptr<Bytes>> free;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();

public:
    std::shared_ptr<Bytes> acquire(size_t size) {
        std::unique_ptr<Bytes> buf;
        {
            std::lock_guard lock(state_->mu);
            if (!state_->free.empty()) {
                buf = std::move(state_->free.back());
                state_->free.pop_back();
            }
        }
        if (!buf) buf = std::make_unique<Bytes>();
        buf->resize(size);
        return {buf.release(), [pool = state_](Bytes* p) {
            std::unique_ptr<Bytes> returned(p);
            std::lock_guard lock(pool->mu);
            if (pool->free.size() < 2) pool->free.push_back(std::move(returned));
        }};
    }
};

#if defined(__APPLE__)
// Opaque handles keep Apple headers out of the engine and the public C ABI.
class MetalFrame {
public:
    MetalFrame(void* texture, void* ready);
    ~MetalFrame();
    MetalFrame(const MetalFrame&) = delete;
    MetalFrame& operator=(const MetalFrame&) = delete;

    uint32_t width() const;
    uint32_t height() const;
    void* texture() const { return texture_; }
    void* ready() const { return ready_; }
    bool wait_until_ready(const std::atomic_bool* cancel = nullptr) const;
    const uint8_t* pixels() const;

private:
    void* const texture_;
    void* const ready_;
    mutable std::once_flag read_once_;
    mutable std::vector<uint8_t> snapshot_;
};
#endif

#if defined(__linux__)
// An immutable display-local EGLImage, retained until the last snapshot or
// presentation completes. Only explicit pixel consumers trigger a download.
struct WindowImage {
    std::shared_ptr<ahb::Buffer> buffer;
    void* display = nullptr;
    uint32_t width = 0, height = 0;
    inline static std::atomic<void*> sdl_display{nullptr};
    inline static std::atomic<uint64_t> downloads{0};
    mutable std::once_flag read;
    mutable const uint8_t* data = nullptr;
    const uint8_t* pixels() const {
        std::call_once(read, [this] {
            ++downloads;
            data = ahb::compositor_pixels(buffer.get());
        });
        return data;
    }
};

struct DmaBufDescriptor {
    int dmabuf_fd = -1;
    int sync_fd = -1;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t drm_fourcc = 0;
    uint32_t stride = 0;
    uint32_t offset = 0;
    uint64_t drm_modifier = 0;
};

// Owns a Linux DMA-BUF prime fd exported by HWUI/Mesa (plus optional sync fence fd)
// for zero-copy GPU presentation via EGL_EXT_image_dma_buf_import, with lazy CPU
// readback only when snapshot/fallback requests pixels().
class DmaBufFrame {
public:
    static bool supported();
    static void set_window_compatible(bool compatible);
    static bool window_compatible();
    explicit DmaBufFrame(const DmaBufDescriptor& desc);
    ~DmaBufFrame();
    DmaBufFrame(const DmaBufFrame&) = delete;
    DmaBufFrame& operator=(const DmaBufFrame&) = delete;

    bool valid() const { return dmabuf_fd_ >= 0 && width_ > 0 && height_ > 0 && stride_ > 0; }
    int fd() const { return dmabuf_fd_; }
    int sync_fd() const { return sync_fd_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t drm_fourcc() const { return drm_fourcc_; }
    uint32_t stride() const { return stride_; }
    uint32_t offset() const { return offset_; }
    uint64_t drm_modifier() const { return drm_modifier_; }
    bool wait_until_ready(int timeout_ms = 1000) const;
    const uint8_t* pixels() const;

private:
    int dmabuf_fd_ = -1;
    int sync_fd_ = -1;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t drm_fourcc_ = 0;
    uint32_t stride_ = 0;
    uint32_t offset_ = 0;
    uint64_t drm_modifier_ = 0;
    mutable std::once_flag read_once_;
    mutable std::vector<uint8_t> snapshot_;
};
#endif

struct SharedFrame {
    std::shared_ptr<const std::vector<uint8_t>> rgba;
#if defined(__APPLE__)
    std::shared_ptr<const MetalFrame> metal;
#endif
#if defined(__linux__)
    std::shared_ptr<const DmaBufFrame> dmabuf;
    std::shared_ptr<const WindowImage> window_image;
    bool is_egl() const { return window_image || is_dmabuf(); }
    uint32_t egl_width() const { return window_image ? window_image->width : dmabuf->width(); }
    uint32_t egl_height() const { return window_image ? window_image->height : dmabuf->height(); }
#else
    bool is_egl() const { return false; }
#endif
    bool is_metal() const {
#if defined(__APPLE__)
        return metal != nullptr;
#else
        return false;
#endif
    }
    bool is_dmabuf() const {
#if defined(__linux__)
        return dmabuf != nullptr && dmabuf->valid();
#else
        return false;
#endif
    }
    const uint8_t* pixels() const {
#if defined(__APPLE__)
        if (metal) return metal->pixels();
#endif
#if defined(__linux__)
        if (window_image) return window_image->pixels();
        if (dmabuf) return dmabuf->pixels();
#endif
        return rgba ? rgba->data() : nullptr;
    }
    explicit operator bool() const { return is_metal() || is_egl() || (rgba && !rgba->empty()); }
};

}  // namespace artlet::gfx
