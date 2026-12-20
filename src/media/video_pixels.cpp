#include "media/video_native.hpp"

#include <algorithm>
#include <cstring>

namespace artlet::media {
namespace {
uint8_t clip(int v) { return static_cast<uint8_t>(std::clamp(v, 0, 255)); }
}  // namespace

bool from_nv12(NV12 s, PixelFormat type, Buffer& dst) {
    const auto [w, h, y, uv, ys, cs, hd, full] = s;
    if (!valid_size(w, h) || !y || !uv || ys < size_t(w) || cs < size_t(w)) return false;
    const size_t plane = size_t(w) * h;
    dst.resize(type == PixelFormat::Rgba ? plane * 4 : plane * 3 / 2);
    if (type != PixelFormat::Rgba) {
        for (int i = 0; i < h; ++i)
            std::memcpy(dst.data() + i * w, y + i * ys, w);
        for (int i = 0; i < h / 2; ++i) {
            auto* row = uv + i * cs;
            if (type == PixelFormat::Nv12) {
                std::memcpy(dst.data() + plane + i * w, row, w);
            } else {
                auto* u = dst.data() + plane + i * (w / 2);
                for (int j = 0; j < w / 2; ++j) {
                    u[j] = row[j * 2];
                    u[plane / 4 + j] = row[j * 2 + 1];
                }
            }
        }
        return true;
    }
    // Fixed point BT.601 / BT.709. Share each chroma sample across a 2x2 block.
    const int scale = full ? 256 : 298, offset = full ? 0 : 16;
    const int rv = full ? (hd ? 403 : 359) : (hd ? 459 : 409);
    const int gu = full ? (hd ? 48 : 88) : (hd ? 55 : 100);
    const int gv = full ? (hd ? 120 : 183) : (hd ? 136 : 208);
    const int bu = full ? (hd ? 475 : 454) : (hd ? 541 : 516);
    for (int i = 0; i < h; i += 2) {
        auto* chroma = uv + i / 2 * cs;
        for (int j = 0; j < w; j += 2) {
            int u = chroma[j] - 128, v = chroma[j + 1] - 128;
            int r = rv * v, g = -gu * u - gv * v, b = bu * u;
            for (int k = 0; k < 2; ++k) {
                auto* p = dst.data() + ((i + k) * w + j) * 4;
                auto* luma = y + (i + k) * ys + j;
                for (int x = 0; x < 2; ++x, p += 4) {
                    int a = scale * (luma[x] - offset) + 128;
                    p[0] = clip((a + r) >> 8);
                    p[1] = clip((a + g) >> 8);
                    p[2] = clip((a + b) >> 8);
                    p[3] = 255;
                }
            }
        }
    }
    return true;
}

bool to_nv12(Bytes src, PixelFormat type, int w, int h, int stride, int dw, int dh, Buffer& dst) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || !valid_size(dw, dh)) return false;
    const size_t plane = size_t(dw) * dh;
    if (type != PixelFormat::Rgba) {
        // MediaCodec byte buffers contain tightly packed planes.
        if ((w | h) & 1 || w != dw || h != dh || src.size() < plane * 3 / 2) return false;
        dst.resize(plane * 3 / 2);
        std::memcpy(dst.data(), src.data(), plane);
        if (type == PixelFormat::Nv12) {
            std::memcpy(dst.data() + plane, src.data() + plane, plane / 2);
        } else {
            for (size_t i = 0; i < plane / 4; ++i) {
                dst[plane + i * 2] = src[plane + i];
                dst[plane + i * 2 + 1] = src[plane + plane / 4 + i];
            }
        }
        return true;
    }
    if (stride < w * 4 || src.size() < size_t(stride) * h) return false;
    dst.resize(plane * 3 / 2);
    // Screen capture can be scaled by scrcpy. Sample at destination pixel centers
    // and average the 2x2 footprint before reducing to limited-range 4:2:0.
    std::vector<int> sx(dw);
    for (int j = 0; j < dw; ++j) sx[j] = ((2 * j + 1) * w / (2 * dw)) * 4;
    for (int i = 0; i < dh; i += 2) {
        auto* row = src.data() + size_t((2 * i + 1) * h / (2 * dh)) * stride;
        auto* next = src.data() + size_t((2 * i + 3) * h / (2 * dh)) * stride;
        for (int j = 0; j < dw; j += 2) {
            int r = 0, g = 0, b = 0;
            for (int k = 0; k < 2; ++k) {
                for (int x = j; x < j + 2; ++x) {
                    auto* p = (k ? next : row) + sx[x];
                    r += p[0]; g += p[1]; b += p[2];
                    dst[(i + k) * dw + x] = 16 + ((66 * p[0] + 129 * p[1] + 25 * p[2] + 128) >> 8);
                }
            }
            auto* uv = dst.data() + plane + i / 2 * dw + j;
            uv[0] = 128 + ((-38 * r - 74 * g + 112 * b + 512) >> 10);
            uv[1] = 128 + ((112 * r - 94 * g - 18 * b + 512) >> 10);
        }
    }
    return true;
}

}  // namespace artlet::media
