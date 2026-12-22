#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "graphics/host_vsync.hpp"

namespace artlet::gfx {

enum class DebugOverlayMode : uint8_t {
    Off = 0,
    Compact = 1,
    Full = 2,
};

bool parse_debug_overlay_mode(std::string_view text, DebugOverlayMode* out);
const char* debug_overlay_mode_name(DebugOverlayMode mode);

struct DebugOverlayBitmap {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t revision = 0;
    // Premultiplied RGBA8 (4 bytes/pixel, top-to-bottom).
    const uint8_t* rgba = nullptr;

    bool valid() const {
        return rgba != nullptr && width > 0 && height > 0 && revision != 0;
    }
};

struct DebugOverlayInput {
    uint32_t android_w = 0;
    uint32_t android_h = 0;
    uint32_t dpi = 420;
    uint32_t window_pixel_w = 0;
    uint32_t window_pixel_h = 0;
    uint32_t window_point_w = 0;
    uint32_t window_point_h = 0;

    double display_refresh_hz = 60.0;
    double effective_refresh_hz = 60.0;
    uint32_t max_fps_cap = 0;
    VsyncSourceKind vsync_source = VsyncSourceKind::Software;
    int sdl_vsync_actual = 0;

    bool freeform_mode = true;
    bool controlled_clock = false;
    bool network_online = true;
    int32_t network_latency_ms = 0;

    uint64_t mem_footprint_bytes = 0;
    uint64_t mem_limit_bytes = 0;
    double cpu_percent = 0.0;
    uint32_t thread_count = 0;

    std::string present_path;
    std::string gl_renderer;
    std::string package_name;
    std::string activity_name;
    std::string guest_backend;

    uint64_t hw_dropped_frames = 0;
    uint64_t sync_dropped_frames = 0;
    uint64_t live_gpu_surfaces = 0;
    uint64_t live_child_surfaces = 0;
    uint64_t live_egl_contexts = 0;
    uint64_t live_surface_textures = 0;
    double readback_ms_p50 = 0.0;
};

// Host-side diagnostic HUD tracker and CPU premultiplied-RGBA8 rasterizer.
// Owned exclusively by the SDL window thread; zero synchronization needed.
class DebugOverlay {
public:
    static constexpr size_t kSparklineBuckets = 64;
    static constexpr int64_t kBucketDurationNs = 200'000'000LL;  // 200ms per bucket (~12.8s window)

    // Records a newly presented Android frame (not HUD-only repaints).
    void record_android_frame(int64_t now_ns, uint64_t frame_id, uint64_t superseded_frames);

    // Tracks end-to-end interactive input -> next presented Android frame latency.
    void record_input_event(int64_t now_ns);
    void record_frame_presented(int64_t present_done_ns);

    // Advances sparkline buckets and re-renders the HUD RGBA bitmap when visible.
    // Returns true if the bitmap contents or visibility changed.
    bool update(int64_t now_ns,
                DebugOverlayMode mode,
                bool visible,
                const DebugOverlayInput& in,
                uint32_t ui_scale);

    DebugOverlayBitmap bitmap() const;
    bool is_visible() const { return visible_; }

private:
    struct FramePoint {
        int64_t ts_ns = 0;
        double dt_ms = 0.0;
    };

    struct SparkBucket {
        float fps = 0.0f;
        float worst_dt_ms = 0.0f;
        bool active = false;
    };

    void advance_buckets(int64_t now_ns, double max_plausible_fps);
    void render_bitmap(int64_t now_ns,
                       DebugOverlayMode mode,
                       const DebugOverlayInput& in,
                       uint32_t ui_scale);

    static constexpr size_t kFrameRingSize = 180;
    std::array<FramePoint, kFrameRingSize> frame_ring_{};
    size_t frame_ring_head_ = 0;
    size_t frame_ring_count_ = 0;
    int64_t last_frame_ts_ns_ = 0;
    uint64_t total_superseded_frames_ = 0;

    // 200ms sparkline timeline ring (oldest -> newest).
    std::array<SparkBucket, kSparklineBuckets> spark_{};
    size_t spark_head_ = 0;
    size_t spark_count_ = 0;
    int64_t current_bucket_start_ns_ = 0;
    uint32_t bucket_frame_count_ = 0;
    double bucket_dt_sum_ms_ = 0.0;
    uint32_t bucket_dt_samples_ = 0;
    double bucket_worst_dt_ms_ = 0.0;

    // Interactive Input -> Present latency tracking.
    int64_t pending_input_ns_ = 0;
    double last_input_to_present_ms_ = -1.0;
    int64_t last_input_sample_ts_ns_ = 0;

    bool visible_ = false;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint64_t revision_ = 0;
    std::vector<uint8_t> pixels_;
};

}  // namespace artlet::gfx
