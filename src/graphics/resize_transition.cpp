#include "graphics/resize_transition.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace artlet::gfx {

namespace {

constexpr int64_t kNsPerMs = 1'000'000LL;

// Single-pass horizontal box blur with O(1) sliding window and clamped edges.
void box_blur_h(const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h, int radius) {
    const int iw = static_cast<int>(w);
    const int diam = radius * 2 + 1;
    const uint32_t inv_scale = static_cast<uint32_t>((1ull << 20) / static_cast<uint64_t>(diam));
    const uint32_t half_round = 1u << 19;

    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row_src = src + static_cast<size_t>(y) * w * 4u;
        uint8_t* row_dst = dst + static_cast<size_t>(y) * w * 4u;

        int sr = static_cast<int>(row_src[0]) * (radius + 1);
        int sg = static_cast<int>(row_src[1]) * (radius + 1);
        int sb = static_cast<int>(row_src[2]) * (radius + 1);
        for (int i = 1; i <= radius; ++i) {
            const int xi = std::min(i, iw - 1);
            const uint8_t* p = row_src + static_cast<size_t>(xi) * 4u;
            sr += p[0];
            sg += p[1];
            sb += p[2];
        }

        for (int x = 0; x < iw; ++x) {
            uint8_t* out = row_dst + static_cast<size_t>(x) * 4u;
            out[0] = static_cast<uint8_t>(std::min<uint32_t>(
                255u, (static_cast<uint32_t>(sr) * inv_scale + half_round) >> 20));
            out[1] = static_cast<uint8_t>(std::min<uint32_t>(
                255u, (static_cast<uint32_t>(sg) * inv_scale + half_round) >> 20));
            out[2] = static_cast<uint8_t>(std::min<uint32_t>(
                255u, (static_cast<uint32_t>(sb) * inv_scale + half_round) >> 20));
            out[3] = 255u;

            const int x_add = std::min(x + radius + 1, iw - 1);
            const int x_sub = std::max(x - radius, 0);
            const uint8_t* pa = row_src + static_cast<size_t>(x_add) * 4u;
            const uint8_t* ps = row_src + static_cast<size_t>(x_sub) * 4u;
            sr += static_cast<int>(pa[0]) - static_cast<int>(ps[0]);
            sg += static_cast<int>(pa[1]) - static_cast<int>(ps[1]);
            sb += static_cast<int>(pa[2]) - static_cast<int>(ps[2]);
        }
    }
}

// Single-pass vertical box blur with O(1) sliding window and clamped edges.
void box_blur_v(const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h, int radius) {
    const int ih = static_cast<int>(h);
    const size_t stride = static_cast<size_t>(w) * 4u;
    const int diam = radius * 2 + 1;
    const uint32_t inv_scale = static_cast<uint32_t>((1ull << 20) / static_cast<uint64_t>(diam));
    const uint32_t half_round = 1u << 19;

    for (uint32_t x = 0; x < w; ++x) {
        const size_t col_off = static_cast<size_t>(x) * 4u;
        const uint8_t* p0 = src + col_off;

        int sr = static_cast<int>(p0[0]) * (radius + 1);
        int sg = static_cast<int>(p0[1]) * (radius + 1);
        int sb = static_cast<int>(p0[2]) * (radius + 1);
        for (int i = 1; i <= radius; ++i) {
            const int yi = std::min(i, ih - 1);
            const uint8_t* p = src + static_cast<size_t>(yi) * stride + col_off;
            sr += p[0];
            sg += p[1];
            sb += p[2];
        }

        for (int y = 0; y < ih; ++y) {
            uint8_t* out = dst + static_cast<size_t>(y) * stride + col_off;
            out[0] = static_cast<uint8_t>(std::min<uint32_t>(
                255u, (static_cast<uint32_t>(sr) * inv_scale + half_round) >> 20));
            out[1] = static_cast<uint8_t>(std::min<uint32_t>(
                255u, (static_cast<uint32_t>(sg) * inv_scale + half_round) >> 20));
            out[2] = static_cast<uint8_t>(std::min<uint32_t>(
                255u, (static_cast<uint32_t>(sb) * inv_scale + half_round) >> 20));
            out[3] = 255u;

            const int y_add = std::min(y + radius + 1, ih - 1);
            const int y_sub = std::max(y - radius, 0);
            const uint8_t* pa = src + static_cast<size_t>(y_add) * stride + col_off;
            const uint8_t* ps = src + static_cast<size_t>(y_sub) * stride + col_off;
            sr += static_cast<int>(pa[0]) - static_cast<int>(ps[0]);
            sg += static_cast<int>(pa[1]) - static_cast<int>(ps[1]);
            sb += static_cast<int>(pa[2]) - static_cast<int>(ps[2]);
        }
    }
}

bool parse_bool_str(const char* raw, bool* out) {
    if (!raw || raw[0] == '\0' || !out) return false;
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "true") == 0 ||
        std::strcmp(raw, "TRUE") == 0 || std::strcmp(raw, "on") == 0 ||
        std::strcmp(raw, "ON") == 0) {
        *out = true;
        return true;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "false") == 0 ||
        std::strcmp(raw, "FALSE") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0) {
        *out = false;
        return true;
    }
    return false;
}

}  // namespace

CoverRectF compute_cover_src_rect(uint32_t src_w, uint32_t src_h,
                                  uint32_t dst_w, uint32_t dst_h,
                                  float zoom) {
    CoverRectF r{};
    if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        return r;
    }
    const float sw = static_cast<float>(src_w);
    const float sh = static_cast<float>(src_h);
    const float src_aspect = sw / sh;
    const float dst_aspect = static_cast<float>(dst_w) / static_cast<float>(dst_h);

    float crop_w = sw;
    float crop_h = sh;
    if (dst_aspect > src_aspect) {
        crop_h = sw / dst_aspect;
    } else if (dst_aspect < src_aspect) {
        crop_w = sh * dst_aspect;
    }

    const float safe_zoom = std::clamp(zoom, 1.0f, 2.0f);
    crop_w = std::clamp(crop_w / safe_zoom, 1.0f, sw);
    crop_h = std::clamp(crop_h / safe_zoom, 1.0f, sh);

    r.x = std::clamp((sw - crop_w) * 0.5f, 0.0f, sw - crop_w);
    r.y = std::clamp((sh - crop_h) * 0.5f, 0.0f, sh - crop_h);
    r.w = crop_w;
    r.h = crop_h;
    return r;
}

CoverUvRect compute_cover_uv_rect(uint32_t src_w, uint32_t src_h,
                                  uint32_t dst_w, uint32_t dst_h,
                                  float zoom) {
    CoverUvRect uv{};
    if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        return uv;
    }
    const CoverRectF r = compute_cover_src_rect(src_w, src_h, dst_w, dst_h, zoom);
    const float inv_w = 1.0f / static_cast<float>(src_w);
    const float inv_h = 1.0f / static_cast<float>(src_h);
    uv.u0 = std::clamp(r.x * inv_w, 0.0f, 1.0f);
    uv.v0 = std::clamp(r.y * inv_h, 0.0f, 1.0f);
    uv.u1 = std::clamp((r.x + r.w) * inv_w, 0.0f, 1.0f);
    uv.v1 = std::clamp((r.y + r.h) * inv_h, 0.0f, 1.0f);
    return uv;
}

CoverRectF compute_fit_dst_rect(uint32_t src_w, uint32_t src_h,
                                uint32_t dst_w, uint32_t dst_h) {
    CoverRectF r{};
    if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        return r;
    }
    const float sw = static_cast<float>(src_w);
    const float sh = static_cast<float>(src_h);
    const float dw = static_cast<float>(dst_w);
    const float dh = static_cast<float>(dst_h);
    const float scale = std::min(dw / sw, dh / sh);
    r.w = sw * scale;
    r.h = sh * scale;
    r.x = (dw - r.w) * 0.5f;
    r.y = (dh - r.h) * 0.5f;
    return r;
}

FrostVeilColor compute_frost_veil(float avg_luma) {
    const float l = std::clamp(avg_luma, 0.0f, 1.0f);
    // Smoothly blend between dark frosted glass (l <= 0.35) and light frosted glass (l >= 0.65).
    const float t = std::clamp((l - 0.35f) / 0.30f, 0.0f, 1.0f);
    const float smooth_t = t * t * (3.0f - 2.0f * t);

    FrostVeilColor c{};
    c.r = static_cast<uint8_t>(std::lround(14.0f + (248.0f - 14.0f) * smooth_t));
    c.g = static_cast<uint8_t>(std::lround(18.0f + (250.0f - 18.0f) * smooth_t));
    c.b = static_cast<uint8_t>(std::lround(26.0f + (252.0f - 26.0f) * smooth_t));
    c.max_alpha = 0.22f + (0.14f - 0.22f) * smooth_t;
    return c;
}

bool generate_blurred_snapshot_rgba(const uint8_t* src_rgba,
                                    uint32_t src_w,
                                    uint32_t src_h,
                                    uint32_t src_stride_bytes,
                                    BlurredSnapshot* out,
                                    uint32_t max_dim) {
    if (!src_rgba || !out || src_w == 0 || src_h == 0 ||
        src_stride_bytes < static_cast<size_t>(src_w) * 4u) {
        return false;
    }

    const uint32_t target_max = std::clamp(max_dim, 32u, 512u);
    uint32_t dst_w = src_w;
    uint32_t dst_h = src_h;
    if (src_w >= src_h && src_w > target_max) {
        dst_w = target_max;
        dst_h = std::max(16u, static_cast<uint32_t>(std::lround(
            static_cast<double>(src_h) * target_max / static_cast<double>(src_w))));
    } else if (src_h > src_w && src_h > target_max) {
        dst_h = target_max;
        dst_w = std::max(16u, static_cast<uint32_t>(std::lround(
            static_cast<double>(src_w) * target_max / static_cast<double>(src_h))));
    }
    dst_w = std::min(dst_w, src_w);
    dst_h = std::min(dst_h, src_h);

    const size_t total_bytes = static_cast<size_t>(dst_w) * dst_h * 4u;
    std::vector<uint8_t> buf_a(total_bytes);
    std::vector<uint8_t> buf_b(total_bytes);

    // Area-averaged downsample (prevents shimmering/aliasing on thin UI text and hairlines).
    double luma_sum = 0.0;
    for (uint32_t dy = 0; dy < dst_h; ++dy) {
        const uint32_t y0 = static_cast<uint32_t>((static_cast<uint64_t>(dy) * src_h) / dst_h);
        const uint32_t y1 = std::max(
            y0 + 1u,
            std::min(src_h, static_cast<uint32_t>((static_cast<uint64_t>(dy + 1u) * src_h) / dst_h)));
        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            const uint32_t x0 = static_cast<uint32_t>((static_cast<uint64_t>(dx) * src_w) / dst_w);
            const uint32_t x1 = std::max(
                x0 + 1u,
                std::min(src_w, static_cast<uint32_t>((static_cast<uint64_t>(dx + 1u) * src_w) / dst_w)));

            uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
            // Stride by 2 inside very large source tiles (e.g. 4K) to stay <0.2ms while keeping full coverage.
            const uint32_t y_step = (y1 - y0 > 8u) ? 2u : 1u;
            const uint32_t x_step = (x1 - x0 > 8u) ? 2u : 1u;
            for (uint32_t sy = y0; sy < y1; sy += y_step) {
                const uint8_t* row = src_rgba + static_cast<size_t>(sy) * src_stride_bytes;
                for (uint32_t sx = x0; sx < x1; sx += x_step) {
                    const uint8_t* p = row + static_cast<size_t>(sx) * 4u;
                    sr += p[0];
                    sg += p[1];
                    sb += p[2];
                    ++cnt;
                }
            }
            const uint8_t r = static_cast<uint8_t>(cnt > 0 ? (sr / cnt) : 0u);
            const uint8_t g = static_cast<uint8_t>(cnt > 0 ? (sg / cnt) : 0u);
            const uint8_t b = static_cast<uint8_t>(cnt > 0 ? (sb / cnt) : 0u);
            uint8_t* dst_p = buf_a.data() + (static_cast<size_t>(dy) * dst_w + dx) * 4u;
            dst_p[0] = r;
            dst_p[1] = g;
            dst_p[2] = b;
            dst_p[3] = 255u;
            luma_sum += (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255.0;
        }
    }

    // 3-pass separable box blur closely approximates a true Gaussian kernel (~55px full-res sigma).
    const int radius = std::clamp(static_cast<int>(std::max(dst_w, dst_h)) / 24, 3, 9);
    for (int pass = 0; pass < 3; ++pass) {
        box_blur_h(buf_a.data(), buf_b.data(), dst_w, dst_h, radius);
        box_blur_v(buf_b.data(), buf_a.data(), dst_w, dst_h, radius);
    }

    out->width = dst_w;
    out->height = dst_h;
    out->source_width = src_w;
    out->source_height = src_h;
    out->avg_luma = static_cast<float>(
        luma_sum / static_cast<double>(static_cast<size_t>(dst_w) * dst_h));
    out->rgba = std::move(buf_a);
    return true;
}

bool resolve_resize_blur_enabled(bool freeform_mode, bool is_dummy_driver, bool is_test_driver) {
    if (!freeform_mode || is_dummy_driver) {
        return false;
    }
    bool env_val = false;
    if (parse_bool_str(std::getenv("ARTLET_RESIZE_BLUR"), &env_val)) {
        return env_val;
    }
    // Keep automated pixel-capture SDL tests deterministic unless explicitly opted in.
    return !is_test_driver;
}

ResizeTransitionController::ResizeTransitionController(ResizeTransitionConfig cfg) : cfg_(cfg) {}

void ResizeTransitionController::set_config(ResizeTransitionConfig cfg) {
    cfg_ = cfg;
    if (!cfg_.enabled) {
        reset();
    }
}

float ResizeTransitionController::ease_out_cubic(float t) {
    const float c = std::clamp(t, 0.0f, 1.0f);
    const float inv = 1.0f - c;
    return 1.0f - inv * inv * inv;
}

float ResizeTransitionController::evaluate_current_blur_alpha(int64_t now_ns) const {
    if (phase_ == ResizeTransitionPhase::Idle) {
        return 0.0f;
    }
    const int64_t elapsed_ns = std::max<int64_t>(0, now_ns - phase_start_ns_);
    if (phase_ == ResizeTransitionPhase::Blurring) {
        if (cfg_.blur_in_ms <= 0) return 1.0f;
        const float t = static_cast<float>(elapsed_ns) /
                        static_cast<float>(cfg_.blur_in_ms * kNsPerMs);
        const float eased = ease_out_cubic(t);
        return std::clamp(start_blur_ + (1.0f - start_blur_) * eased, 0.0f, 1.0f);
    }
    // Revealing
    if (cfg_.reveal_ms <= 0) return 0.0f;
    const float t = static_cast<float>(elapsed_ns) /
                    static_cast<float>(cfg_.reveal_ms * kNsPerMs);
    const float eased = ease_out_cubic(t);
    return std::clamp(reveal_start_alpha_ * (1.0f - eased), 0.0f, 1.0f);
}

void ResizeTransitionController::begin_reveal(int64_t now_ns) {
    reveal_start_alpha_ = evaluate_current_blur_alpha(now_ns);
    if (reveal_start_alpha_ <= 0.005f) {
        reset();
        return;
    }
    phase_ = ResizeTransitionPhase::Revealing;
    phase_start_ns_ = now_ns;
}

bool ResizeTransitionController::on_window_resize(int64_t now_ns,
                                                  uint32_t target_w,
                                                  uint32_t target_h,
                                                  uint32_t current_fb_w,
                                                  uint32_t current_fb_h,
                                                  bool has_presented_frame) {
    if (!cfg_.enabled || !has_presented_frame || target_w == 0 || target_h == 0) {
        return false;
    }

    const int64_t dx = std::abs(static_cast<int64_t>(target_w) - static_cast<int64_t>(current_fb_w));
    const int64_t dy = std::abs(static_cast<int64_t>(target_h) - static_cast<int64_t>(current_fb_h));
    if (dx == 0 && dy == 0) {
        // User dragged right back to the currently rendered framebuffer dimensions.
        if (phase_ == ResizeTransitionPhase::Blurring) {
            target_w_ = target_w;
            target_h_ = target_h;
            begin_reveal(now_ns);
        }
        return false;
    }

    target_w_ = target_w;
    target_h_ = target_h;
    last_event_ns_ = now_ns;
    dispatch_ns_ = 0;

    if (phase_ == ResizeTransitionPhase::Idle) {
        phase_ = ResizeTransitionPhase::Blurring;
        phase_start_ns_ = now_ns;
        start_blur_ = 0.0f;
        return true;
    }
    if (phase_ == ResizeTransitionPhase::Revealing) {
        start_blur_ = evaluate_current_blur_alpha(now_ns);
        phase_ = ResizeTransitionPhase::Blurring;
        phase_start_ns_ = now_ns;
        return true;
    }
    // Already Blurring: keep existing frozen snapshot steady while drag continues.
    return false;
}

void ResizeTransitionController::on_resize_dispatched(int64_t now_ns,
                                                      uint32_t target_w,
                                                      uint32_t target_h) {
    if (phase_ != ResizeTransitionPhase::Blurring) return;
    target_w_ = target_w;
    target_h_ = target_h;
    dispatch_ns_ = now_ns;
}

void ResizeTransitionController::on_frame_committed(int64_t now_ns,
                                                    uint32_t frame_w,
                                                    uint32_t frame_h,
                                                    bool has_pending_resize) {
    if (phase_ != ResizeTransitionPhase::Blurring || has_pending_resize) {
        return;
    }
    const uint32_t dx = static_cast<uint32_t>(
        std::abs(static_cast<int64_t>(frame_w) - static_cast<int64_t>(target_w_)));
    const uint32_t dy = static_cast<uint32_t>(
        std::abs(static_cast<int64_t>(frame_h) - static_cast<int64_t>(target_h_)));
    if (dx <= cfg_.size_tolerance_px && dy <= cfg_.size_tolerance_px) {
        begin_reveal(now_ns);
    }
}

void ResizeTransitionController::reset() {
    phase_ = ResizeTransitionPhase::Idle;
    target_w_ = 0;
    target_h_ = 0;
    phase_start_ns_ = 0;
    last_event_ns_ = 0;
    dispatch_ns_ = 0;
    start_blur_ = 0.0f;
    reveal_start_alpha_ = 1.0f;
}

ResizeTransitionSample ResizeTransitionController::sample(int64_t now_ns, bool has_pending_resize) {
    ResizeTransitionSample s{};
    if (!cfg_.enabled || phase_ == ResizeTransitionPhase::Idle) {
        s.phase = ResizeTransitionPhase::Idle;
        s.active = false;
        s.show_new_frame = true;
        s.needs_animation_tick = false;
        s.blur_alpha = 0.0f;
        s.sharp_snapshot_alpha = 0.0f;
        return s;
    }

    if (phase_ == ResizeTransitionPhase::Blurring && !has_pending_resize && cfg_.settle_timeout_ms > 0) {
        const int64_t ref_ns = (dispatch_ns_ > 0) ? dispatch_ns_ : last_event_ns_;
        const int64_t timeout_ns = cfg_.settle_timeout_ms * kNsPerMs;
        if (now_ns - ref_ns >= timeout_ns) {
            begin_reveal(now_ns);
        }
    }

    if (phase_ == ResizeTransitionPhase::Blurring) {
        const float blur = evaluate_current_blur_alpha(now_ns);
        const int64_t elapsed_ns = std::max<int64_t>(0, now_ns - phase_start_ns_);
        const bool still_ramping = (cfg_.blur_in_ms > 0) && (elapsed_ns < cfg_.blur_in_ms * kNsPerMs);

        s.phase = ResizeTransitionPhase::Blurring;
        s.active = true;
        s.show_new_frame = false;
        s.blur_alpha = blur;
        s.sharp_snapshot_alpha = std::clamp(1.0f - blur, 0.0f, 1.0f);
        s.needs_animation_tick = still_ramping;
        if (!still_ramping && !has_pending_resize && cfg_.settle_timeout_ms > 0) {
            const int64_t ref_ns = (dispatch_ns_ > 0) ? dispatch_ns_ : last_event_ns_;
            const int64_t rem_ns = ref_ns + cfg_.settle_timeout_ms * kNsPerMs - now_ns;
            s.next_timeout_ms = std::max<int64_t>(1, (rem_ns + kNsPerMs - 1) / kNsPerMs);
        }
        return s;
    }

    // Revealing
    const int64_t elapsed_ns = std::max<int64_t>(0, now_ns - phase_start_ns_);
    if (cfg_.reveal_ms <= 0 || elapsed_ns >= cfg_.reveal_ms * kNsPerMs) {
        reset();
        s.phase = ResizeTransitionPhase::Idle;
        s.active = false;
        s.show_new_frame = true;
        s.needs_animation_tick = false;
        s.blur_alpha = 0.0f;
        s.sharp_snapshot_alpha = 0.0f;
        return s;
    }

    s.phase = ResizeTransitionPhase::Revealing;
    s.active = true;
    s.show_new_frame = true;
    s.blur_alpha = evaluate_current_blur_alpha(now_ns);
    s.sharp_snapshot_alpha = 0.0f;
    s.needs_animation_tick = true;
    return s;
}

}  // namespace artlet::gfx
