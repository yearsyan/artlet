#include "graphics/snapshot_image.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>

namespace artlet::gfx {
namespace {

struct Color {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
};

// High-contrast 8-color palette chosen for legibility on both light and dark UIs.
constexpr std::array<Color, 8> kSomPalette = {{
    {220, 38, 38, 255},   // Red
    {37, 99, 235, 255},   // Blue
    {5, 150, 105, 255},   // Emerald
    {217, 119, 6, 255},   // Amber
    {124, 58, 237, 255},  // Violet
    {8, 145, 178, 255},   // Cyan
    {192, 38, 211, 255},  // Magenta
    {13, 148, 136, 255},  // Teal
}};

// Crisp 5x7 digit glyphs (bits 4..0 left-to-right).
constexpr std::array<std::array<uint8_t, 7>, 10> kDigitGlyphs5x7 = {{
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // '0'
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // '1'
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},  // '2'
    {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},  // '3'
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // '4'
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // '5'
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // '6'
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // '7'
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // '8'
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // '9'
}};

struct RectI {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
};

int64_t rect_overlap_area(const RectI& a, const RectI& b) {
    const int32_t ox = std::min(a.x1, b.x1) - std::max(a.x0, b.x0);
    const int32_t oy = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
    if (ox <= 0 || oy <= 0) return 0;
    return static_cast<int64_t>(ox) * static_cast<int64_t>(oy);
}

void blend_pixel(uint8_t* px, Color c) {
    if (c.a == 255) {
        px[0] = c.r;
        px[1] = c.g;
        px[2] = c.b;
        px[3] = 255;
        return;
    }
    const uint32_t a = c.a;
    const uint32_t inv = 255u - a;
    px[0] = static_cast<uint8_t>((c.r * a + px[0] * inv + 127u) / 255u);
    px[1] = static_cast<uint8_t>((c.g * a + px[1] * inv + 127u) / 255u);
    px[2] = static_cast<uint8_t>((c.b * a + px[2] * inv + 127u) / 255u);
    px[3] = 255;
}

void fill_rect(uint8_t* rgba,
               uint32_t img_w,
               uint32_t img_h,
               uint32_t img_stride,
               int32_t x,
               int32_t y,
               int32_t w,
               int32_t h,
               Color c) {
    if (w <= 0 || h <= 0) return;
    const int32_t x0 = std::max<int32_t>(0, x);
    const int32_t y0 = std::max<int32_t>(0, y);
    const int32_t x1 = std::min<int32_t>(static_cast<int32_t>(img_w), x + w);
    const int32_t y1 = std::min<int32_t>(static_cast<int32_t>(img_h), y + h);
    if (x0 >= x1 || y0 >= y1) return;
    for (int32_t py = y0; py < y1; ++py) {
        uint8_t* row = rgba + static_cast<size_t>(py) * img_stride + static_cast<size_t>(x0) * 4u;
        for (int32_t px = x0; px < x1; ++px) {
            blend_pixel(row, c);
            row += 4;
        }
    }
}

void draw_border(uint8_t* rgba,
                 uint32_t img_w,
                 uint32_t img_h,
                 uint32_t img_stride,
                 int32_t x,
                 int32_t y,
                 int32_t w,
                 int32_t h,
                 int32_t thickness,
                 Color c) {
    if (w <= 0 || h <= 0 || thickness <= 0) return;
    const int32_t t = std::min(thickness, std::min(w, h));
    fill_rect(rgba, img_w, img_h, img_stride, x, y, w, t, c);
    fill_rect(rgba, img_w, img_h, img_stride, x, y + h - t, w, t, c);
    fill_rect(rgba, img_w, img_h, img_stride, x, y + t, t, h - 2 * t, c);
    fill_rect(rgba, img_w, img_h, img_stride, x + w - t, y + t, t, h - 2 * t, c);
}

void draw_digits(uint8_t* rgba,
                 uint32_t img_w,
                 uint32_t img_h,
                 uint32_t img_stride,
                 int32_t x,
                 int32_t y,
                 int32_t scale,
                 const std::string& digits,
                 Color c) {
    int32_t cx = x;
    for (char ch : digits) {
        if (ch >= '0' && ch <= '9') {
            const auto& glyph = kDigitGlyphs5x7[static_cast<size_t>(ch - '0')];
            for (int row = 0; row < 7; ++row) {
                for (int col = 0; col < 5; ++col) {
                    if ((glyph[static_cast<size_t>(row)] & (1u << (4 - col))) != 0) {
                        fill_rect(rgba, img_w, img_h, img_stride,
                                  cx + col * scale, y + row * scale, scale, scale, c);
                    }
                }
            }
        }
        cx += 6 * scale;
    }
}

}  // namespace

void compute_scaled_dimensions(uint32_t src_w,
                               uint32_t src_h,
                               uint32_t max_dim,
                               double scale,
                               uint32_t* out_w,
                               uint32_t* out_h) {
    if (src_w == 0 || src_h == 0) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;
        return;
    }
    double factor = 1.0;
    if (scale > 0.0 && scale < 1.0) {
        factor = std::clamp(scale, 0.1, 1.0);
    }
    const uint32_t cur_max = std::max(src_w, src_h);
    if (max_dim > 0 && static_cast<double>(cur_max) * factor > static_cast<double>(max_dim)) {
        factor = static_cast<double>(max_dim) / static_cast<double>(cur_max);
    }
    if (factor >= 0.9999) {
        if (out_w) *out_w = src_w;
        if (out_h) *out_h = src_h;
        return;
    }
    const uint32_t w = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(src_w * factor)));
    const uint32_t h = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(src_h * factor)));
    if (out_w) *out_w = std::min(src_w, w);
    if (out_h) *out_h = std::min(src_h, h);
}

bool downscale_rgba_area(const uint8_t* src,
                         uint32_t src_w,
                         uint32_t src_h,
                         uint32_t src_stride,
                         uint32_t dst_w,
                         uint32_t dst_h,
                         std::vector<uint8_t>* out_rgba) {
    if (!src || !out_rgba || src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0 ||
        src_stride < src_w * 4u) {
        return false;
    }

    out_rgba->resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u);
    uint8_t* dst = out_rgba->data();

    if (dst_w == src_w && dst_h == src_h) {
        const size_t row_bytes = static_cast<size_t>(src_w) * 4u;
        for (uint32_t y = 0; y < src_h; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * row_bytes,
                        src + static_cast<size_t>(y) * src_stride,
                        row_bytes);
        }
        return true;
    }

    const double scale_x = static_cast<double>(src_w) / static_cast<double>(dst_w);
    const double scale_y = static_cast<double>(src_h) / static_cast<double>(dst_h);

    for (uint32_t dy = 0; dy < dst_h; ++dy) {
        const double sy0 = static_cast<double>(dy) * scale_y;
        const double sy1 = std::min(static_cast<double>(src_h), static_cast<double>(dy + 1) * scale_y);
        const uint32_t iy0 = static_cast<uint32_t>(std::floor(sy0));
        const uint32_t iy1 = std::min(src_h, static_cast<uint32_t>(std::ceil(sy1)));

        uint8_t* dst_row = dst + static_cast<size_t>(dy) * dst_w * 4u;
        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            const double sx0 = static_cast<double>(dx) * scale_x;
            const double sx1 = std::min(static_cast<double>(src_w), static_cast<double>(dx + 1) * scale_x);
            const uint32_t ix0 = static_cast<uint32_t>(std::floor(sx0));
            const uint32_t ix1 = std::min(src_w, static_cast<uint32_t>(std::ceil(sx1)));

            double r_sum = 0.0, g_sum = 0.0, b_sum = 0.0, a_sum = 0.0, w_sum = 0.0;
            for (uint32_t sy = iy0; sy < iy1; ++sy) {
                const double wy = std::min(sy1, static_cast<double>(sy + 1)) -
                                  std::max(sy0, static_cast<double>(sy));
                if (wy <= 0.0) continue;
                const uint8_t* src_row = src + static_cast<size_t>(sy) * src_stride;
                for (uint32_t sx = ix0; sx < ix1; ++sx) {
                    const double wx = std::min(sx1, static_cast<double>(sx + 1)) -
                                      std::max(sx0, static_cast<double>(sx));
                    const double weight = wx * wy;
                    if (weight <= 0.0) continue;
                    const uint8_t* px = src_row + static_cast<size_t>(sx) * 4u;
                    r_sum += px[0] * weight;
                    g_sum += px[1] * weight;
                    b_sum += px[2] * weight;
                    a_sum += px[3] * weight;
                    w_sum += weight;
                }
            }
            if (w_sum > 0.0) {
                const double inv = 1.0 / w_sum;
                dst_row[dx * 4u + 0] = static_cast<uint8_t>(std::clamp(std::lround(r_sum * inv), 0L, 255L));
                dst_row[dx * 4u + 1] = static_cast<uint8_t>(std::clamp(std::lround(g_sum * inv), 0L, 255L));
                dst_row[dx * 4u + 2] = static_cast<uint8_t>(std::clamp(std::lround(b_sum * inv), 0L, 255L));
                dst_row[dx * 4u + 3] = static_cast<uint8_t>(std::clamp(std::lround(a_sum * inv), 0L, 255L));
            }
        }
    }
    return true;
}

void draw_som_overlay(uint8_t* rgba,
                      uint32_t img_w,
                      uint32_t img_h,
                      uint32_t img_stride,
                      uint32_t src_w,
                      uint32_t src_h,
                      const std::vector<SomDrawBox>& boxes) {
    if (!rgba || img_w == 0 || img_h == 0 || src_w == 0 || src_h == 0 || boxes.empty()) {
        return;
    }

    const double sx = static_cast<double>(img_w) / static_cast<double>(src_w);
    const double sy = static_cast<double>(img_h) / static_cast<double>(src_h);
    const int32_t iw = static_cast<int32_t>(img_w);
    const int32_t ih = static_cast<int32_t>(img_h);
    const int32_t border_w = (img_h >= 900u) ? 2 : 1;
    const int32_t font_scale = (img_h >= 1500u) ? 3 : ((img_h >= 640u) ? 2 : 1);
    const int32_t pad_x = 2 * font_scale + 1;
    const int32_t pad_y = font_scale + 2;

    struct ScaledBox {
        int32_t ref;
        int32_t x0, y0, x1, y1;
        Color color;
    };
    std::vector<ScaledBox> scaled;
    scaled.reserve(boxes.size());

    // Pass 1: Draw all bounding boxes first so badges drawn in Pass 2 always stay legible on top.
    for (const auto& box : boxes) {
        if (box.ref <= 0) continue;
        int32_t x0 = std::clamp(static_cast<int32_t>(std::floor(box.left * sx)), 0, iw - 1);
        int32_t y0 = std::clamp(static_cast<int32_t>(std::floor(box.top * sy)), 0, ih - 1);
        int32_t x1 = std::clamp(static_cast<int32_t>(std::ceil(box.right * sx)), x0 + 1, iw);
        int32_t y1 = std::clamp(static_cast<int32_t>(std::ceil(box.bottom * sy)), y0 + 1, ih);
        const int32_t bw = x1 - x0;
        const int32_t bh = y1 - y0;
        if (bw < 2 || bh < 2) continue;

        const Color color = kSomPalette[static_cast<size_t>(box.ref - 1) % kSomPalette.size()];
        // Subtle 1px dark outer halo keeps colored borders crisp on bright white backgrounds.
        if (bw >= 4 && bh >= 4) {
            draw_border(rgba, img_w, img_h, img_stride,
                        x0 - 1, y0 - 1, bw + 2, bh + 2, 1, Color{15, 23, 42, 160});
        }
        draw_border(rgba, img_w, img_h, img_stride, x0, y0, bw, bh, border_w, color);
        scaled.push_back(ScaledBox{box.ref, x0, y0, x1, y1, color});
    }

    // Pass 2: Place and draw numbered badges with overlap avoidance.
    std::vector<RectI> placed_badges;
    placed_badges.reserve(scaled.size());
    constexpr Color kBadgeText{255, 255, 255, 255};
    constexpr Color kBadgeOutline{15, 23, 42, 230};

    for (const auto& b : scaled) {
        const std::string label = std::to_string(b.ref);
        const int32_t text_w = static_cast<int32_t>(label.size()) * 6 * font_scale - font_scale;
        const int32_t text_h = 7 * font_scale;
        const int32_t badge_w = text_w + 2 * pad_x;
        const int32_t badge_h = text_h + 2 * pad_y;

        auto make_clamped = [&](int32_t x, int32_t y) -> RectI {
            int32_t cx = std::clamp(x, 0, std::max(0, iw - badge_w));
            int32_t cy = std::clamp(y, 0, std::max(0, ih - badge_h));
            return RectI{cx, cy, cx + badge_w, cy + badge_h};
        };

        const std::array<RectI, 6> candidates = {{
            make_clamped(b.x0, b.y0),                                   // Top-left inside
            make_clamped(b.x0, b.y0 - badge_h),                         // Top-left above
            make_clamped(b.x1 - badge_w, b.y0),                         // Top-right inside
            make_clamped(b.x0, b.y1 - badge_h),                         // Bottom-left inside
            make_clamped(b.x1 - badge_w, b.y1 - badge_h),               // Bottom-right inside
            make_clamped((b.x0 + b.x1 - badge_w) / 2, (b.y0 + b.y1 - badge_h) / 2),  // Center
        }};

        RectI best = candidates[0];
        int64_t best_overlap = -1;
        for (const auto& cand : candidates) {
            int64_t overlap = 0;
            for (const auto& prev : placed_badges) {
                overlap += rect_overlap_area(cand, prev);
            }
            if (best_overlap < 0 || overlap < best_overlap) {
                best_overlap = overlap;
                best = cand;
                if (overlap == 0) break;
            }
        }
        placed_badges.push_back(best);

        fill_rect(rgba, img_w, img_h, img_stride,
                  best.x0 - 1, best.y0 - 1, badge_w + 2, badge_h + 2, kBadgeOutline);
        fill_rect(rgba, img_w, img_h, img_stride,
                  best.x0, best.y0, badge_w, badge_h, b.color);
        draw_digits(rgba, img_w, img_h, img_stride,
                    best.x0 + pad_x, best.y0 + pad_y, font_scale, label, kBadgeText);
    }
}

}  // namespace artlet::gfx
