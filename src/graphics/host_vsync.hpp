#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace artlet::gfx {

enum class VsyncSourceKind : uint32_t {
    Software = 1,
    Controlled = 2,
    HostDisplay = 3,
};

enum class TimingSampleKind : uint32_t {
    Nominal = 0,    // Frequency-only metadata (e.g. SDL display mode)
    Predicted = 1,  // Predicted physical VBlank (e.g. macOS DisplayLink)
    Presented = 2,  // Confirmed compositor presentation (e.g. Wayland wp_presentation)
};

struct DisplayTimingSample {
    int64_t timestamp_ns = 0;
    uint32_t refresh_num = 60;
    uint32_t refresh_den = 1;
    uint64_t display_id = 0;
    uint64_t generation = 0;
    TimingSampleKind kind = TimingSampleKind::Nominal;
};

struct VsyncPulse {
    uint64_t generation = 0;
    int64_t slot = 0;
    uint64_t vsync_id = 0;
    int64_t intended_vsync_ns = 0;
    int64_t frame_interval_ns = 16'666'667LL;
    int64_t deadline_ns = 0;
    int64_t expected_presentation_ns = 0;
    int64_t request_ns = 0;
    int64_t missed_slots = 0;
    bool pumped_sync = false;
    bool anomaly = false;
};

struct VsyncArmResult {
    bool newly_armed = false;
    uint64_t arm_generation = 0;
    int64_t target_slot = -1;
    int64_t target_ns = 0;
};

struct VsyncConsumeResult {
    enum class Action {
        None = 0,
        Rearm = 1,
        Deliver = 2,
    };
    Action action = Action::None;
    int64_t rearm_target_ns = 0;
    VsyncPulse pulse{};
};

// Pure deterministic VSync timeline engine with rational refresh rate math:
//   T(n) = epoch_ns + floor(n * 1_000_000_000 * eff_den / eff_num)
// Uses 128-bit integer arithmetic so 60Hz, 59.94Hz (60000/1001), 90Hz, 120Hz, 144Hz
// never accumulate rounding drift over arbitrary durations.
class VsyncTimeline {
public:
    VsyncTimeline();

    void reset(uint32_t refresh_num = 60, uint32_t refresh_den = 1, uint32_t cadence_divisor = 1);

    // Ordinary requests target a future slot. A fresh child update may still
    // use the next undelivered slot just after its boundary. Idempotent while armed.
    VsyncArmResult arm(int64_t now_ns, int64_t child_update_ns = 0);

    // Consumes an expired timer wakeup at now_ns.
    // - If not armed -> Action::None.
    // - If woke early (due_slot < armed_target_slot_) -> Action::Rearm(armed_target_ns_).
    // - If anomalous non-monotonic timestamp -> increments anomaly count, Action::Rearm(next).
    // - Otherwise delivers due_slot ONCE, skipping any missed slots without burst replay.
    VsyncConsumeResult consume_due(int64_t now_ns);

    // Deterministically consumes a synchronous pump (wait-idle / advance-clock / ctl gesture).
    // Invalidates any armed timer and guarantees strictly monotonic timestamp & vsync_id.
    VsyncPulse consume_sync_pump(int64_t now_ns);

    // Cancels any pending armed timer without delivering a pulse.
    void cancel_arm();

    // Returns a coherent upcoming VSync timeline snapshot for getLatestVsyncEventData()
    // without mutating armed/delivered state (allocates a unique vsync_id).
    VsyncPulse query_latest_data(int64_t now_ns);

    // Updates rational refresh rate and/or app cadence divisor (e.g. divisor=2 for 60Hz on 120Hz).
    // Invalid or implausible rates (<15Hz or >360Hz) fall back safely to 60/1.
    // Returns true if an armed timer needs to be re-armed at the new target_ns.
    bool reconfigure_rate(uint32_t refresh_num,
                          uint32_t refresh_den,
                          uint32_t cadence_divisor,
                          int64_t now_ns,
                          int64_t* out_rearm_target_ns = nullptr);

    // Applies a DisplayTimingSample:
    // - Nominal updates frequency only.
    // - Predicted / Presented updates frequency and phase-aligns epoch_ns_ without regressing time.
    // Returns true if an armed timer needs to be re-armed at out_rearm_target_ns.
    bool apply_display_sample(const DisplayTimingSample& sample,
                              int64_t now_ns,
                              int64_t* out_rearm_target_ns = nullptr);

    int64_t slot_time_ns(int64_t slot) const;
    int64_t floor_slot(int64_t now_ns) const;

    bool is_armed() const { return armed_; }
    uint64_t timeline_generation() const { return timeline_generation_; }
    uint64_t arm_generation() const { return arm_generation_; }
    int64_t last_delivered_slot() const { return last_delivered_slot_; }
    int64_t last_delivered_timestamp_ns() const { return last_delivered_timestamp_ns_; }
    int64_t armed_target_ns() const { return armed_target_ns_; }
    int64_t frame_interval_ns() const { return frame_interval_ns_; }
    double effective_refresh_hz() const;
    double display_refresh_hz() const;
    uint32_t refresh_num() const { return refresh_num_; }
    uint32_t refresh_den() const { return refresh_den_; }
    uint32_t cadence_divisor() const { return cadence_divisor_; }
    uint64_t total_missed_slots() const { return total_missed_slots_; }
    uint64_t total_anomalies() const { return total_anomalies_; }

private:
    void set_rational_locked(uint32_t num, uint32_t den, uint32_t divisor);

    uint32_t refresh_num_ = 60;
    uint32_t refresh_den_ = 1;
    uint32_t cadence_divisor_ = 1;
    uint64_t eff_num_ = 60;
    uint64_t eff_den_ = 1;
    int64_t frame_interval_ns_ = 16'666'667LL;

    uint64_t timeline_generation_ = 1;
    uint64_t arm_generation_ = 0;
    bool epoch_initialized_ = false;
    int64_t epoch_ns_ = 0;
    int64_t last_delivered_slot_ = -1;
    int64_t last_delivered_timestamp_ns_ = 0;
    uint64_t next_vsync_id_ = 1;

    bool armed_ = false;
    int64_t last_realtime_wake_ns_ = 0;
    int64_t armed_target_slot_ = -1;
    int64_t armed_target_ns_ = 0;
    int64_t first_request_ns_ = 0;

    uint64_t total_missed_slots_ = 0;
    uint64_t total_anomalies_ = 0;
};

// Android's MessageQueue watches a one-shot timer descriptor directly.
// Linux uses timerfd and macOS uses kqueue with EVFILT_TIMER.
class HostVsyncEngine {
public:
    static HostVsyncEngine& instance();

    // Initializes (or re-initializes) the engine and returns the readable wakeup FD
    // to register on Android's MessageQueue (or -1 on error).
    int init(bool controlled);

    // Shuts down OS timer resources cleanly. Safe to call multiple times.
    void shutdown();

    bool is_initialized() const { return initialized_.load(std::memory_order_acquire); }
    int wake_fd() const;

    // Called from Java HostVsyncScheduler.scheduleVsync() when realtime delivery is needed.
    void schedule_next();

    // Producer hint only. The main Looper still owns the request and timer.
    void note_child_update();

    // Called from Java MessageQueue FD listener when wake_fd becomes readable.
    // Drains the FD, consumes due slot, re-arms if early/anomalous, and returns true if
    // out_pulse should be delivered to DisplayEventReceivers.
    bool consume_fd_wakeup(VsyncPulse* out_pulse, int64_t* out_wake_ns);

    // Called from Java HostVsyncScheduler.pumpPendingVsync() for synchronous pumping.
    VsyncPulse consume_sync_pump();

    // Cancels any pending timer arm (e.g. when no receivers remain pending or paused).
    void cancel_pending();

    // Coherent timeline snapshot for DisplayEventReceiver.getLatestVsyncEventData().
    VsyncPulse query_latest_data();

    // Updates host display timing (called by SDL3 display discovery / macOS DisplayLink).
    // Returns true if effective refresh rate changed (so Java DisplayInfo should refresh).
    bool update_display_timing(const DisplayTimingSample& sample);

    // Optional explicit software/CLI refresh rate override (e.g. --refresh-hz 120).
    // Passing 0 clears override so host display discovery governs the refresh rate.
    void set_refresh_rate_override(uint32_t num, uint32_t den = 1);
    bool has_refresh_rate_override() const;

    // Optional application cadence cap (e.g. 60 on a 120Hz display -> cadence_divisor = 2).
    void set_max_fps_cap(uint32_t max_fps);

    // Pauses/resumes timer delivery (e.g. minimized/occluded window).
    void set_paused(bool paused);
    bool is_paused() const;

    // External phase-bearing wakeup signal (e.g. macOS DisplayLink callback).
    void signal_external_display_pulse(const DisplayTimingSample& sample);

    // Consumes any pending effective refresh-rate change triggered asynchronously (e.g. from
    // macOS DisplayLink) so the SDL main thread can safely notify Java DisplayInfo.
    bool consume_pending_rate_notification(float* out_refresh_hz);

    // Snapshot of current effective refresh rate & source.
    double effective_refresh_hz() const;
    double display_refresh_hz() const;
    int64_t frame_interval_ns() const;
    uint32_t max_fps_cap() const;
    VsyncSourceKind source_kind() const;

private:
    HostVsyncEngine() = default;
    ~HostVsyncEngine();

    void arm_os_timer_locked(int64_t target_ns);
    void disarm_os_timer_locked();
    void drain_fd_locked();
    uint32_t compute_cadence_divisor_locked(uint32_t num, uint32_t den) const;
    void publish_display_config_locked();
    int64_t published_interval_ns_ = 0;
    int64_t last_display_pulse_ns_ = 0;

    mutable std::mutex mu_;
    std::atomic<bool> initialized_{false};
    std::atomic<int64_t> child_update_ns_{0};
    bool controlled_ = false;
    bool paused_ = false;
    uint32_t max_fps_cap_ = 0;
    uint32_t override_refresh_num_ = 0;
    uint32_t override_refresh_den_ = 1;
    bool pending_rate_notify_ = false;
    float pending_rate_notify_hz_ = 60.0f;
    VsyncSourceKind source_kind_ = VsyncSourceKind::Software;
    VsyncTimeline timeline_;

    int timer_fd_ = -1;
};

}  // namespace artlet::gfx
