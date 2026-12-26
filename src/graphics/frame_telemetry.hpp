#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "agent/json.hpp"

namespace artlet::gfx {

enum class FrameCause : uint32_t {
    Unknown = 0,
    RealtimeVsync = 1,
    ControlledPump = 2,
    CtlGesturePump = 3,
    CtlForcedCommit = 4,
    WaitIdleForced = 5,
    ActivityTransition = 6,
    RendererRetry = 7,
    InteractiveVsync = 8,
};

enum class VsyncSourceTag : uint32_t {
    Unknown = 0,
    Software = 1,
    Controlled = 2,
    HostDisplay = 3,
};

enum class InputSourceTag : uint32_t {
    Unknown = 0,
    ControlRpc = 1,
    SdlInteractive = 2,
};

enum class InputKindTag : uint32_t {
    Unknown = 0,
    Tap = 1,
    TouchDown = 2,
    TouchMove = 3,
    TouchUp = 4,
    TouchCancel = 5,
    Swipe = 6,
    LongPress = 7,
    Key = 8,
    Text = 9,
};

enum class RendererKindTag : uint32_t {
    Unknown = 0,
    Cpu = 1,
    Gpu = 2,
};

enum class SdlWakeReason : uint32_t {
    Timeout = 0,
    InputOrWindowEvent = 1,
    FrameCommit = 2,
};

struct VsyncSample {
    uint64_t generation = 0;
    int64_t slot = 0;
    uint64_t vsync_id = 0;
    int64_t request_ns = 0;
    int64_t scheduled_ns = 0;
    int64_t wake_ns = 0;
    int64_t dispatch_ns = 0;
    int64_t frame_start_ns = 0;
    int64_t missed_slots = 0;
    uint32_t receiver_count = 0;
    uint32_t source_kind = 0;
    uint32_t flags = 0;  // bit 0: pumped_sync, bit 1: anomaly
};

struct FrameSample {
    uint64_t frame_id = 0;
    uint64_t vsync_id = 0;
    uint64_t root_generation = 0;
    uint64_t committed_input_seq = 0;
    uint64_t fingerprint = 0;
    uint64_t tree_hash = 0;
    int64_t intended_vsync_ns = 0;
    int64_t traversal_start_ns = 0;
    int64_t draw_start_ns = 0;
    int64_t tree_dump_ns = 0;
    int64_t commit_enter_ns = 0;
    int64_t tree_parse_ns = 0;
    int64_t pixel_copy_ns = 0;
    int64_t fingerprint_ns = 0;
    int64_t lock_wait_ns = 0;
    int64_t commit_done_ns = 0;
    uint32_t cause = 0;
    uint32_t renderer_kind = 0;
    uint8_t visual_changed = 0;
    uint8_t tree_changed = 0;
};

struct SdlPresentSample {
    uint64_t frame_id = 0;
    uint64_t committed_input_seq = 0;
    uint64_t superseded_frames = 0;
    int64_t commit_done_ns = 0;
    int64_t wake_received_ns = 0;
    int64_t copy_start_ns = 0;
    int64_t copy_end_ns = 0;
    int64_t upload_start_ns = 0;
    int64_t upload_end_ns = 0;
    int64_t present_start_ns = 0;
    int64_t present_return_ns = 0;
    uint8_t new_frame = 0;
    uint8_t visual_changed = 0;
};

struct InputSample {
    uint64_t input_seq = 0;
    uint32_t source = 0;
    uint32_t kind = 0;
    int64_t received_ns = 0;
    int64_t dispatched_ns = 0;
    int64_t first_commit_ns = 0;
    int64_t first_visual_change_ns = 0;
    int64_t first_sdl_present_return_ns = 0;
    uint64_t first_commit_frame_id = 0;
    uint64_t first_visual_frame_id = 0;
    uint64_t first_sdl_frame_id = 0;
};

struct PendingFrameTiming {
    bool valid = false;
    uint32_t cause = 0;
    uint64_t vsync_id = 0;
    int64_t intended_vsync_ns = 0;
    int64_t traversal_start_ns = 0;
    int64_t draw_start_ns = 0;
    int64_t tree_dump_ns = 0;
};

// Bounded, opt-in frame scheduling telemetry.
// Disabled by default (single relaxed atomic check on hot paths).
// Enabled via --vsync-diag or ARTLET_VSYNC_DIAG=1.
class FrameTelemetry {
public:
    static constexpr size_t kVsyncRingCapacity = 4096;
    static constexpr size_t kFrameRingCapacity = 4096;
    static constexpr size_t kSdlRingCapacity = 4096;
    static constexpr size_t kInputRingCapacity = 2048;

    static constexpr uint32_t kVsyncFlagPumpedSync = 1u << 0;
    static constexpr uint32_t kVsyncFlagAnomaly = 1u << 1;

    static FrameTelemetry& instance();

    void set_enabled(bool enabled);
    void shutdown();
    bool enabled() const { return enabled_.load(std::memory_order_relaxed); }
    void trace_gap(const char* phase, int64_t start_ns, int64_t end_ns) const;

    // Clears all sample rings and starts a fresh measurement window. Returns new generation.
    uint64_t reset();

    void set_display_config(VsyncSourceTag source,
                            double refresh_hz,
                            int64_t frame_interval_ns,
                            int64_t clock_offset_ns);

    void set_sdl_info(const std::string& video_driver,
                      const std::string& renderer_name,
                      int sdl_version,
                      int vsync_requested,
                      int vsync_actual);

    void record_vsync(const VsyncSample& sample);
    void record_vsync_anomaly(uint64_t count = 1);

    // Captures Java-side per-frame timing right before nativeCommitFrame/nativeCommitGpuFrame.
    void set_pending_frame_timing(const PendingFrameTiming& timing);
    void clear_pending_frame_timing();

    // Records a committed frame, automatically merging PendingFrameTiming, updating matching
    // VsyncSample.frame_start_ns, and completing open InputSamples.
    using ReadFingerprint = std::function<std::optional<uint64_t>(const std::atomic_bool&)>;
    void record_frame_commit(uint64_t frame_id,
                             uint64_t root_generation,
                             uint64_t committed_input_seq,
                             uint64_t fingerprint,
                             uint64_t tree_hash,
                             RendererKindTag renderer_kind,
                             int64_t commit_enter_ns,
                             int64_t tree_parse_ns,
                             int64_t pixel_copy_ns,
                             int64_t fingerprint_ns,
                             int64_t lock_wait_ns,
                             int64_t commit_done_ns,
                             ReadFingerprint deferred = {});

    void record_sdl_wakeup(SdlWakeReason reason);
    void record_sdl_present(const SdlPresentSample& sample);

    void record_input_received(uint64_t input_seq,
                               InputSourceTag source,
                               InputKindTag kind,
                               int64_t received_ns);
    void record_input_dispatched(uint64_t input_seq, int64_t dispatched_ns);

    json::Value build_stats_json(bool include_samples) const;

private:
    FrameTelemetry();
    ~FrameTelemetry();

    struct VisualJob {
        uint64_t generation;
        uint64_t index;
        ReadFingerprint read;
    };
    void process_visual_jobs();
    void set_fingerprint_locked(FrameSample& sample, uint64_t fingerprint);
    void stamp_inputs_locked(const FrameSample& frame);

    template <typename T, size_t N>
    struct Ring {
        std::array<T, N> data{};
        size_t head = 0;   // next write index
        size_t count = 0;  // stored elements (<= N)
        uint64_t total = 0;
        uint64_t overwritten = 0;

        void clear() {
            head = 0;
            count = 0;
            total = 0;
            overwritten = 0;
        }

        T& push(const T& item) {
            T& slot = data[head];
            slot = item;
            head = (head + 1) % N;
            if (count < N) {
                ++count;
            } else {
                ++overwritten;
            }
            ++total;
            return slot;
        }

        const T& at_chronological(size_t i) const {
            size_t start = (count < N) ? 0 : head;
            return data[(start + i) % N];
        }

        T& at_chronological(size_t i) {
            size_t start = (count < N) ? 0 : head;
            return data[(start + i) % N];
        }
    };

    std::atomic<bool> enabled_{false};
    mutable std::mutex mu_;

    uint64_t reset_generation_ = 0;
    int64_t window_start_ns_ = 0;

    VsyncSourceTag vsync_source_ = VsyncSourceTag::Software;
    double display_refresh_hz_ = 60.0;
    int64_t frame_interval_ns_ = 16'666'667LL;
    int64_t clock_offset_ns_ = 0;

    std::string sdl_video_driver_;
    std::string sdl_renderer_name_;
    int sdl_version_ = 0;
    int sdl_vsync_requested_ = 0;
    int sdl_vsync_actual_ = 0;

    uint64_t vsync_missed_slots_total_ = 0;
    uint64_t vsync_late_latches_total_ = 0;
    uint64_t vsync_anomalies_total_ = 0;
    uint64_t frames_visual_changed_ = 0;
    uint64_t visual_pending_ = 0;
    uint64_t visual_skipped_ = 0;
    std::deque<VisualJob> visual_jobs_;
    std::condition_variable visual_ready_;
    std::thread visual_worker_;
    std::mutex lifecycle_mu_;
    std::atomic_bool stopping_{false};
    bool has_fingerprint_ = false;
    uint64_t last_frame_fingerprint_ = 0;
    uint64_t last_tree_hash_ = 0;

    std::array<uint64_t, 10> frames_by_cause_{};

    uint64_t sdl_new_frame_presents_ = 0;
    uint64_t sdl_superseded_frames_total_ = 0;
    uint64_t sdl_loop_wakeups_total_ = 0;
    uint64_t sdl_timeout_wakeups_total_ = 0;
    uint64_t sdl_event_wakeups_total_ = 0;
    uint64_t sdl_frame_wakeups_total_ = 0;

    PendingFrameTiming pending_frame_{};

    Ring<VsyncSample, kVsyncRingCapacity> vsync_ring_;
    Ring<FrameSample, kFrameRingCapacity> frame_ring_;
    Ring<SdlPresentSample, kSdlRingCapacity> sdl_ring_;
    Ring<InputSample, kInputRingCapacity> input_ring_;
};

}  // namespace artlet::gfx
