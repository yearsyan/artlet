#include "graphics/surface_transaction.hpp"
#include "graphics/host_surface_registry.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <poll.h>
#include <unistd.h>

namespace artlet::gfx {

PendingBuffer::PendingBuffer(ahb::Buffer* b, int fd) : buffer(b), fence(fd) {
    ahb::acquire(buffer);
}

PendingBuffer::~PendingBuffer() {
    if (fence >= 0) close(fence);
    ahb::release(buffer);
}

bool PendingBuffer::ready() const {
    if (fence < 0) return true;
    pollfd p{fence, POLLIN, 0};
    // An interrupted poll says nothing about the fence. Retry on the next
    // frame instead of taking a snapshot of a buffer still being written.
    return poll(&p, 1, 0) > 0 && (p.revents & POLLIN) && !(p.revents & (POLLERR | POLLNVAL));
}

namespace {

uint8_t byte(int value) { return uint8_t(std::clamp(value, 0, 255)); }

float half_to_float(uint16_t h) {
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    const float sign = (h & 0x8000u) ? -1.0f : 1.0f;
    if (exp == 0) return sign * std::ldexp(float(mant), -24);
    if (exp == 31) return mant ? 0.0f : sign * INFINITY;
    return sign * std::ldexp(float(mant + 0x0400u), int(exp) - 25);
}

// Host buffers use tightly packed RGB or semiplanar 4:2:0. The host window
// consumes premultiplied RGBA8888 even when the producer submits HDR pixels.
void rgba(uint8_t* out, const uint8_t* in, const ahb::Desc& d, int x, int y) {
    size_t i = size_t(y) * d.stride + x;
    out[3] = 255;
    switch (d.format) {
        case 1: case 2: case 3: {
            memcpy(out, in + i * (d.format == 3 ? 3 : 4), d.format == 1 ? 4 : 3);
            break;
        }
        case 4: {
            uint16_t rgb;
            memcpy(&rgb, in + i * 2, 2);
            out[0] = (rgb >> 11) * 255 / 31;
            out[1] = ((rgb >> 5) & 63) * 255 / 63;
            out[2] = (rgb & 31) * 255 / 31;
            break;
        }
        case 0x16: {
            for (int c = 0; c < 4; ++c) {
                uint16_t raw;
                memcpy(&raw, in + i * 8 + c * 2, 2);
                out[c] = byte(std::lround(std::clamp(half_to_float(raw), 0.f, 1.f) * 255.f));
            }
            break;
        }
        case 0x2b: {
            uint32_t rgb;
            memcpy(&rgb, in + i * 4, 4);
            for (int c = 0; c < 3; ++c) out[c] = uint8_t(rgb >> (c * 10 + 2));
            out[3] = (rgb >> 30) * 85;
            break;
        }
        case 0x38:
            out[0] = in[i];
            out[1] = out[2] = 0;
            break;
        case 0x23: case 0x36: {
            // Default SDR BT.601 limited range. P010 stores the high ten bits.
            auto sample = [&](size_t n) { return int(in[d.format == 0x36 ? 2 * n + 1 : n]); };
            size_t uv = (size_t(d.height) + y / 2) * d.stride + (x & ~1);
            int luma = 298 * (sample(i) - 16) + 128;
            int u = sample(uv) - 128, v = sample(uv + 1) - 128;
            out[0] = byte((luma + 409*v) >> 8);
            out[1] = byte((luma - 100*u - 208*v) >> 8);
            out[2] = byte((luma + 516*u) >> 8);
            break;
        }
    }
}

}  // namespace

std::shared_ptr<const FrameSnapshot> PendingBuffer::latch(int64_t time) const {
    ahb::Desc d{};
    ahb::describe(buffer, &d);
    const auto* pixels = ahb::compositor_pixels(buffer);
    if (!pixels || d.format == 0x21 || uint64_t(d.width) * d.height > (128ull << 20)) return {};
    auto frame = std::make_shared<FrameSnapshot>();
    frame->width = d.width;
    frame->height = d.height;
    frame->timestamp_ns = time;
    frame->frame_number = uint64_t(time);
    frame->rgba.resize(size_t(d.width) * d.height * 4);
    if (d.format == 1 && d.stride == d.width) {
        memcpy(frame->rgba.data(), pixels, frame->rgba.size());
    } else {
        for (int y = 0; y < frame->height; ++y)
            for (int x = 0; x < frame->width; ++x)
                rgba(frame->rgba.data() + (size_t(y) * d.width + x) * 4, pixels, d, x, y);
    }
    return frame;
}

void SurfaceLayer::rebuild(bool opaque, uint64_t sequence) {
    dirty = false;
    frame.reset();
    if (!source) return;
    int left = 0, top = 0, w = source->width, h = source->height;
    if (source_crop.right > source_crop.left && source_crop.bottom > source_crop.top) {
        left = std::max(0, source_crop.left);
        top = std::max(0, source_crop.top);
        w = std::min(w, source_crop.right) - left;
        h = std::min(h, source_crop.bottom) - top;
        if (w <= 0 || h <= 0) return;
    }
    const bool rotate = transform & 4;
    if (!(transform & 7) && !opaque && w == source->width && h == source->height) {
        frame = source;
        return;
    }
    auto result = std::make_shared<FrameSnapshot>();
    result->width = rotate ? h : w;
    result->height = rotate ? w : h;
    result->frame_number = sequence;
    result->timestamp_ns = source->timestamp_ns;
    result->rgba.resize(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        auto* row = source->rgba.data() + (size_t(top + y) * source->width + left) * 4;
        if (!(transform & 7) && !opaque) {
            memcpy(result->rgba.data() + size_t(y) * w * 4, row, size_t(w) * 4);
            continue;
        }
        for (int x = 0; x < w; ++x) {
            // Native window transforms apply reflections before clockwise rotation.
            int u = (transform & 1) ? w - x - 1 : x;
            int v = (transform & 2) ? h - y - 1 : y;
            size_t index = rotate ? size_t(u) * h + (h - 1 - v) : size_t(v) * w + u;
            auto* out = result->rgba.data() + index * 4;
            memcpy(out, row + x * 4, 4);
            if (opaque) out[3] = 255;
        }
    }
    frame = std::move(result);
}

}  // namespace artlet::gfx
