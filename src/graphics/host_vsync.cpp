#include "graphics/host_vsync.hpp"
#include "platform/frame_timer.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <numeric>
#include <unistd.h>

#if defined(__linux__)
#include <sys/timerfd.h>
#else
#include <fcntl.h>
#include <sys/event.h>
#endif

#include "graphics/frame_telemetry.hpp"
#include "graphics/host_egl.hpp"
#include "platform/pal.hpp"

namespace artlet::gfx {

namespace {

__extension__ using Int128 = __int128;

constexpr int64_t kNanosPerSec = 1'000'000'000LL;
constexpr double kMinPlausibleHz = 15.0;
constexpr double kMaxPlausibleHz = 360.0;

bool sanitize_rate(uint32_t in_num, uint32_t in_den, uint32_t* out_num, uint32_t* out_den) {
    if (in_num == 0 || in_den == 0) {
        *out_num = 60;
        *out_den = 1;
        return false;
    }
    const double hz = static_cast<double>(in_num) / static_cast<double>(in_den);
    if (!std::isfinite(hz) || hz < kMinPlausibleHz || hz > kMaxPlausibleHz) {
        *out_num = 60;
        *out_den = 1;
        return false;
    }
    const uint32_t g = std::gcd(in_num, in_den);
    *out_num = in_num / g;
    *out_den = in_den / g;
    return true;
}

int64_t period_for_slots(int64_t slots, uint64_t eff_num, uint64_t eff_den) {
    if (slots == 0 || eff_num == 0) return 0;
    const Int128 numer =
        static_cast<Int128>(slots) * static_cast<Int128>(kNanosPerSec) * static_cast<Int128>(eff_den);
    return static_cast<int64_t>(numer / static_cast<Int128>(eff_num));
}

}  // namespace

VsyncTimeline::VsyncTimeline() {
    reset(60, 1, 1);
}

void VsyncTimeline::set_rational_locked(uint32_t num, uint32_t den, uint32_t divisor) {
    uint32_t s_num = 60;
    uint32_t s_den = 1;
    sanitize_rate(num, den, &s_num, &s_den);
    const uint32_t s_div = std::max<uint32_t>(1, std::min<uint32_t>(24, divisor));

    refresh_num_ = s_num;
    refresh_den_ = s_den;
    cadence_divisor_ = s_div;

    const uint64_t raw_num = static_cast<uint64_t>(s_num);
    const uint64_t raw_den = static_cast<uint64_t>(s_den) * static_cast<uint64_t>(s_div);
    const uint64_t g = std::gcd(raw_num, raw_den);
    eff_num_ = raw_num / g;
    eff_den_ = raw_den / g;

    // Rounded nominal interval for FrameTimeline/Choreographer display reporting.
    const Int128 numer = static_cast<Int128>(kNanosPerSec) * static_cast<Int128>(eff_den_) +
                         static_cast<Int128>(eff_num_ / 2);
    frame_interval_ns_ = static_cast<int64_t>(numer / static_cast<Int128>(eff_num_));
}

void VsyncTimeline::reset(uint32_t refresh_num, uint32_t refresh_den, uint32_t cadence_divisor) {
    set_rational_locked(refresh_num, refresh_den, cadence_divisor);
    timeline_generation_ = 1;
    arm_generation_ = 0;
    epoch_initialized_ = false;
    epoch_ns_ = 0;
    last_delivered_slot_ = -1;
    last_delivered_timestamp_ns_ = 0;
    next_vsync_id_ = 1;
    armed_ = false;
    last_realtime_wake_ns_ = 0;
    armed_target_slot_ = -1;
    armed_target_ns_ = 0;
    first_request_ns_ = 0;
    total_missed_slots_ = 0;
    total_anomalies_ = 0;
}

int64_t VsyncTimeline::slot_time_ns(int64_t slot) const {
    return epoch_ns_ + period_for_slots(slot, eff_num_, eff_den_);
}

int64_t VsyncTimeline::floor_slot(int64_t now_ns) const {
    if (now_ns <= epoch_ns_) return 0;
    const Int128 elapsed = static_cast<Int128>(now_ns - epoch_ns_);
    const Int128 denom = static_cast<Int128>(kNanosPerSec) * static_cast<Int128>(eff_den_);
    int64_t slot = static_cast<int64_t>((elapsed * static_cast<Int128>(eff_num_)) / denom);
    while (slot_time_ns(slot + 1) <= now_ns) ++slot;
    while (slot > 0 && slot_time_ns(slot) > now_ns) --slot;
    return slot;
}

VsyncArmResult VsyncTimeline::arm(int64_t now_ns, int64_t child_update_ns) {
    if (armed_) {
        return {false, arm_generation_, armed_target_slot_, armed_target_ns_};
    }
    if (!epoch_initialized_) {
        epoch_initialized_ = true;
        epoch_ns_ = now_ns;
        last_delivered_slot_ = 0;
    }
    const int64_t current = floor_slot(now_ns);
    const int64_t boundary = slot_time_ns(current);
    // The producer and the Looper run independently. Crossing an unarmed
    // boundary by a few microseconds should not turn one frame into two.
    // Use the nearest pulse only if it is still available. Reserve half the
    // period for traversal and keep the same minimum spacing from the last
    // actual wake, even when the Looper was previously blocked.
    const int64_t window = frame_interval_ns_ / 2;
    const bool latch = child_update_ns > 0 && child_update_ns <= now_ns &&
            last_realtime_wake_ns_ > 0 && current == last_delivered_slot_ + 1 &&
            now_ns - last_realtime_wake_ns_ >= frame_interval_ns_ - window &&
            child_update_ns > last_realtime_wake_ns_ && child_update_ns >= boundary - window &&
            now_ns - boundary <= window;
    int64_t target_slot = latch ? current : std::max(last_delivered_slot_ + 1, current + 1);
    int64_t target_ns = slot_time_ns(target_slot);
    while (target_ns <= last_delivered_timestamp_ns_ || (!latch && target_ns <= now_ns)) {
        ++target_slot;
        target_ns = slot_time_ns(target_slot);
    }
    armed_ = true;
    armed_target_slot_ = target_slot;
    armed_target_ns_ = target_ns;
    first_request_ns_ = now_ns;
    ++arm_generation_;
    return {true, arm_generation_, target_slot, target_ns};
}

VsyncConsumeResult VsyncTimeline::consume_due(int64_t now_ns) {
    VsyncConsumeResult out;
    if (!armed_) {
        out.action = VsyncConsumeResult::Action::None;
        return out;
    }
    if (!epoch_initialized_) {
        armed_ = false;
        out.action = VsyncConsumeResult::Action::None;
        return out;
    }
    const int64_t due_slot = floor_slot(now_ns);
    if (due_slot < armed_target_slot_) {
        // Woke early (spurious wake or timer jitter): do NOT deliver early; re-arm exact target.
        out.action = VsyncConsumeResult::Action::Rearm;
        out.rearm_target_ns = armed_target_ns_;
        return out;
    }

    const int64_t intended_ns = slot_time_ns(due_slot);
    if (intended_ns <= last_delivered_timestamp_ns_) {
        // Monotonic safety without blind clamping: defer to the next valid future slot.
        ++total_anomalies_;
        int64_t next_slot = std::max(due_slot + 1, armed_target_slot_ + 1);
        int64_t next_ns = slot_time_ns(next_slot);
        while (next_ns <= last_delivered_timestamp_ns_ || next_ns <= now_ns) {
            ++next_slot;
            next_ns = slot_time_ns(next_slot);
        }
        armed_target_slot_ = next_slot;
        armed_target_ns_ = next_ns;
        ++arm_generation_;
        out.action = VsyncConsumeResult::Action::Rearm;
        out.rearm_target_ns = next_ns;
        return out;
    }

    const int64_t missed = std::max<int64_t>(0, due_slot - armed_target_slot_);
    total_missed_slots_ += static_cast<uint64_t>(missed);

    armed_ = false;
    last_realtime_wake_ns_ = now_ns;
    last_delivered_slot_ = due_slot;
    last_delivered_timestamp_ns_ = intended_ns;

    out.action = VsyncConsumeResult::Action::Deliver;
    out.pulse.generation = timeline_generation_;
    out.pulse.slot = due_slot;
    out.pulse.vsync_id = next_vsync_id_++;
    out.pulse.intended_vsync_ns = intended_ns;
    out.pulse.frame_interval_ns = frame_interval_ns_;
    out.pulse.deadline_ns = slot_time_ns(due_slot + 1);
    out.pulse.expected_presentation_ns = slot_time_ns(due_slot + 2);
    out.pulse.request_ns = first_request_ns_;
    out.pulse.missed_slots = missed;
    out.pulse.pumped_sync = false;
    out.pulse.anomaly = false;
    return out;
}

VsyncPulse VsyncTimeline::consume_sync_pump(int64_t now_ns) {
    armed_ = false;
    last_realtime_wake_ns_ = 0;
    ++arm_generation_;
    if (!epoch_initialized_) {
        epoch_initialized_ = true;
        epoch_ns_ = now_ns;
    }
    const int64_t ts = std::max(now_ns, last_delivered_timestamp_ns_ + 1);
    const int64_t slot = std::max(last_delivered_slot_, floor_slot(ts));
    last_delivered_slot_ = slot;
    last_delivered_timestamp_ns_ = ts;

    VsyncPulse pulse;
    pulse.generation = timeline_generation_;
    pulse.slot = slot;
    pulse.vsync_id = next_vsync_id_++;
    pulse.intended_vsync_ns = ts;
    pulse.frame_interval_ns = frame_interval_ns_;
    pulse.deadline_ns = ts + frame_interval_ns_;
    pulse.expected_presentation_ns = ts + (frame_interval_ns_ * 2);
    pulse.request_ns = first_request_ns_ > 0 ? first_request_ns_ : now_ns;
    pulse.missed_slots = 0;
    pulse.pumped_sync = true;
    pulse.anomaly = false;
    return pulse;
}

void VsyncTimeline::cancel_arm() {
    last_realtime_wake_ns_ = 0;
    if (armed_) {
        armed_ = false;
        ++arm_generation_;
    }
}

VsyncPulse VsyncTimeline::query_latest_data(int64_t now_ns) {
    if (!epoch_initialized_) {
        epoch_initialized_ = true;
        epoch_ns_ = now_ns;
    }
    int64_t slot = floor_slot(now_ns);
    int64_t deadline = slot_time_ns(slot + 1);
    if (deadline <= now_ns) {
        ++slot;
        deadline = slot_time_ns(slot + 1);
    }
    VsyncPulse pulse;
    pulse.generation = timeline_generation_;
    pulse.slot = slot;
    pulse.vsync_id = next_vsync_id_++;
    pulse.intended_vsync_ns = slot_time_ns(slot);
    pulse.frame_interval_ns = frame_interval_ns_;
    pulse.deadline_ns = deadline;
    pulse.expected_presentation_ns = slot_time_ns(slot + 2);
    pulse.request_ns = now_ns;
    pulse.missed_slots = 0;
    pulse.pumped_sync = false;
    pulse.anomaly = false;
    return pulse;
}

bool VsyncTimeline::reconfigure_rate(uint32_t refresh_num,
                                     uint32_t refresh_den,
                                     uint32_t cadence_divisor,
                                     int64_t now_ns,
                                     int64_t* out_rearm_target_ns) {
    uint32_t new_num = 60;
    uint32_t new_den = 1;
    sanitize_rate(refresh_num, refresh_den, &new_num, &new_den);
    const uint32_t new_div = std::max<uint32_t>(1, std::min<uint32_t>(24, cadence_divisor));

    if (new_num == refresh_num_ && new_den == refresh_den_ && new_div == cadence_divisor_) {
        return false;
    }

    set_rational_locked(new_num, new_den, new_div);
    last_realtime_wake_ns_ = 0;
    ++timeline_generation_;
    ++arm_generation_;
    epoch_initialized_ = true;
    epoch_ns_ = std::max(now_ns, last_delivered_timestamp_ns_);
    last_delivered_slot_ = 0;

    if (armed_) {
        // Preserve already-due armed work instead of pushing it forward into the future.
        if (armed_target_ns_ <= now_ns && armed_target_ns_ > last_delivered_timestamp_ns_) {
            armed_target_slot_ = 0;
            if (out_rearm_target_ns) *out_rearm_target_ns = now_ns;
            return true;
        }
        int64_t target_slot = 1;
        int64_t target_ns = slot_time_ns(target_slot);
        while (target_ns <= last_delivered_timestamp_ns_ || target_ns <= now_ns) {
            ++target_slot;
            target_ns = slot_time_ns(target_slot);
        }
        armed_target_slot_ = target_slot;
        armed_target_ns_ = target_ns;
        if (out_rearm_target_ns) *out_rearm_target_ns = target_ns;
        return true;
    }
    return false;
}

bool VsyncTimeline::apply_display_sample(const DisplayTimingSample& sample,
                                         int64_t now_ns,
                                         int64_t* out_rearm_target_ns) {
    bool rearm_needed = reconfigure_rate(
        sample.refresh_num, sample.refresh_den, cadence_divisor_, now_ns, out_rearm_target_ns);

    if (sample.kind == TimingSampleKind::Nominal || sample.timestamp_ns <= 0) {
        return rearm_needed;
    }

    // Measure phase error strictly against the PHYSICAL display grid (refresh_num_/refresh_den_),
    // NOT the divided effective cadence period. On a 120Hz display capped to 60Hz (divisor=2),
    // odd physical pulses sit at +8.333ms which has 0 phase error against the physical grid,
    // keeping a stable modulo class (0 mod 2) without alternating epochs or starving delivery.
    const int64_t phys_period_ns = std::max<int64_t>(1, period_for_slots(1, refresh_num_, refresh_den_));
    if (!epoch_initialized_) {
        int64_t anchor = sample.timestamp_ns;
        if (anchor > now_ns) {
            const int64_t steps_back = ((anchor - now_ns) / phys_period_ns) + 1;
            anchor -= period_for_slots(steps_back, refresh_num_, refresh_den_);
            while (anchor > now_ns) {
                anchor -= period_for_slots(1, refresh_num_, refresh_den_);
            }
        }
        epoch_initialized_ = true;
        epoch_ns_ = anchor;
        last_delivered_slot_ = -1;
    } else {
        // Compute signed residual of sample.timestamp_ns relative to the nearest physical slot
        // on our existing epoch_ns_ grid: residual in [-phys_period/2, +phys_period/2].
        const int64_t diff = sample.timestamp_ns - epoch_ns_;
        int64_t rem = diff % phys_period_ns;
        if (rem < 0) rem += phys_period_ns;
        int64_t phase_err = (rem > phys_period_ns / 2) ? (rem - phys_period_ns) : rem;
        // Ignore sub-250us measurement jitter.
        if (std::abs(phase_err) < 250'000LL) {
            return rearm_needed;
        }
        // Shift epoch_ns_ by the small physical phase error, preserving the exact modulo class
        // of capped cadence slots (e.g. every 2nd physical slot at divisor=2).
        epoch_ns_ += phase_err;
        while (epoch_ns_ > now_ns) {
            epoch_ns_ -= period_for_slots(1, eff_num_, eff_den_);
        }
    }

    ++timeline_generation_;
    ++arm_generation_;
    if (last_delivered_timestamp_ns_ >= epoch_ns_) {
        last_delivered_slot_ = floor_slot(last_delivered_timestamp_ns_);
    } else {
        last_delivered_slot_ = -1;
    }

    if (armed_) {
        // Preserve already-due armed work: if the previously armed target is already due at now_ns,
        // keep armed_target_slot_ <= floor_slot(now_ns) so the imminent FD consumption delivers
        // instead of infinitely re-arming into the future.
        if (armed_target_ns_ <= now_ns) {
            const int64_t due_slot = floor_slot(now_ns);
            if (slot_time_ns(due_slot) > last_delivered_timestamp_ns_) {
                armed_target_slot_ = due_slot;
                armed_target_ns_ = slot_time_ns(due_slot);
                return rearm_needed;
            }
        }
        int64_t target_slot = std::max(last_delivered_slot_ + 1, floor_slot(now_ns) + 1);
        int64_t target_ns = slot_time_ns(target_slot);
        while (target_ns <= last_delivered_timestamp_ns_ || target_ns <= now_ns) {
            ++target_slot;
            target_ns = slot_time_ns(target_slot);
        }
        armed_target_slot_ = target_slot;
        armed_target_ns_ = target_ns;
        if (out_rearm_target_ns) *out_rearm_target_ns = target_ns;
        return true;
    }
    return rearm_needed;
}

double VsyncTimeline::effective_refresh_hz() const {
    return static_cast<double>(eff_num_) / static_cast<double>(eff_den_);
}

double VsyncTimeline::display_refresh_hz() const {
    return static_cast<double>(refresh_num_) / static_cast<double>(refresh_den_);
}

// ---- HostVsyncEngine ----

HostVsyncEngine& HostVsyncEngine::instance() {
    static HostVsyncEngine inst;
    return inst;
}

HostVsyncEngine::~HostVsyncEngine() {
    shutdown();
}

uint32_t HostVsyncEngine::compute_cadence_divisor_locked(uint32_t num, uint32_t den) const {
    if (max_fps_cap_ == 0 || num == 0 || den == 0) return 1;
    const double hz = static_cast<double>(num) / static_cast<double>(den);
    if (hz <= static_cast<double>(max_fps_cap_) + 0.5) return 1;
    const uint32_t div = static_cast<uint32_t>(std::ceil(hz / static_cast<double>(max_fps_cap_)));
    return std::max<uint32_t>(1, std::min<uint32_t>(24, div));
}

void HostVsyncEngine::publish_display_config_locked() {
    // Native Looper clients may be the only frame consumers. Publish a
    // cadence change even if Java never requests another display pulse.
    const int64_t interval = timeline_.frame_interval_ns();
    if (interval != published_interval_ns_) {
        published_interval_ns_ = interval;
        HostEglLayer::instance().on_vsync(0, interval);
    }
    VsyncSourceTag tag = VsyncSourceTag::Software;
    if (source_kind_ == VsyncSourceKind::Controlled) {
        tag = VsyncSourceTag::Controlled;
    } else if (source_kind_ == VsyncSourceKind::HostDisplay) {
        tag = VsyncSourceTag::HostDisplay;
    }
    FrameTelemetry::instance().set_display_config(
        tag, timeline_.effective_refresh_hz(), timeline_.frame_interval_ns(), 0);
}

int HostVsyncEngine::init(bool controlled) {
    shutdown();
    std::lock_guard<std::mutex> lock(mu_);
    controlled_ = controlled;
    paused_ = false;
    source_kind_ = controlled ? VsyncSourceKind::Controlled : VsyncSourceKind::Software;
    const uint32_t init_num = override_refresh_num_ > 0 ? override_refresh_num_ : 60u;
    const uint32_t init_den = override_refresh_num_ > 0 ? override_refresh_den_ : 1u;
    const uint32_t div = compute_cadence_divisor_locked(init_num, init_den);
    timeline_.reset(init_num, init_den, div);
    child_update_ns_.store(0, std::memory_order_relaxed);
    last_display_pulse_ns_ = 0;
    published_interval_ns_ = 0;

    timer_fd_ = pal::create_frame_timer();
    if (timer_fd_ < 0) return -1;
    initialized_.store(true, std::memory_order_release);
    publish_display_config_locked();
    return timer_fd_;
}

void HostVsyncEngine::shutdown() {
    std::lock_guard<std::mutex> lock(mu_);
    initialized_.store(false, std::memory_order_release);
    timeline_.cancel_arm();
    paused_ = false;
    if (timer_fd_ >= 0) {
        ::close(timer_fd_);
        timer_fd_ = -1;
    }
}

int HostVsyncEngine::wake_fd() const {
    std::lock_guard<std::mutex> lock(mu_);
    return timer_fd_;
}

void HostVsyncEngine::arm_os_timer_locked(int64_t target_ns) {
    pal::arm_frame_timer(timer_fd_, target_ns);
}

void HostVsyncEngine::disarm_os_timer_locked() {
    if (timer_fd_ < 0) return;
#if defined(__linux__)
    struct itimerspec zero {};
    ::timerfd_settime(timer_fd_, 0, &zero, nullptr);
#else
    struct kevent event {};
    EV_SET(&event, 1, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
    while (::kevent(timer_fd_, &event, 1, nullptr, 0, nullptr) < 0 && errno == EINTR) {}
#endif
    drain_fd_locked();
}

void HostVsyncEngine::drain_fd_locked() {
    pal::drain_frame_timer(timer_fd_);
}

void HostVsyncEngine::note_child_update() {
    child_update_ns_.store(pal::host_monotonic_ns(), std::memory_order_relaxed);
}

void HostVsyncEngine::schedule_next() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_.load(std::memory_order_acquire) || controlled_ || paused_) {
        return;
    }
    // The invalidation callback may have been coalesced with other work.
    // Consume the hint once, without taking a producer lock on the Looper.
    const auto update_ns = child_update_ns_.exchange(0, std::memory_order_relaxed);
    const int64_t now_ns = pal::host_monotonic_ns();
    const auto res = timeline_.arm(now_ns, update_ns);
    if (res.newly_armed) {
        arm_os_timer_locked(res.target_ns);
    }
}

bool HostVsyncEngine::consume_fd_wakeup(VsyncPulse* out_pulse, int64_t* out_wake_ns) {
    std::lock_guard<std::mutex> lock(mu_);
    const int64_t wake_ns = pal::host_monotonic_ns();
    drain_fd_locked();
    if (!initialized_.load(std::memory_order_acquire) || controlled_ || paused_) {
        timeline_.cancel_arm();
        return false;
    }
    const uint64_t prev_anomalies = timeline_.total_anomalies();
    const auto res = timeline_.consume_due(wake_ns);
    if (timeline_.total_anomalies() > prev_anomalies) {
        FrameTelemetry::instance().record_vsync_anomaly(
            timeline_.total_anomalies() - prev_anomalies);
    }
    if (res.action == VsyncConsumeResult::Action::Rearm) {
        arm_os_timer_locked(res.rearm_target_ns);
        return false;
    }
    if (res.action == VsyncConsumeResult::Action::Deliver) {
        HostEglLayer::instance().on_vsync(res.pulse.intended_vsync_ns, res.pulse.frame_interval_ns);
        if (out_pulse) *out_pulse = res.pulse;
        if (out_wake_ns) *out_wake_ns = wake_ns;
        return true;
    }
    return false;
}

VsyncPulse HostVsyncEngine::consume_sync_pump() {
    std::lock_guard<std::mutex> lock(mu_);
    disarm_os_timer_locked();
    return timeline_.consume_sync_pump(pal::host_monotonic_ns());
}

void HostVsyncEngine::cancel_pending() {
    std::lock_guard<std::mutex> lock(mu_);
    timeline_.cancel_arm();
    disarm_os_timer_locked();
}

VsyncPulse HostVsyncEngine::query_latest_data() {
    std::lock_guard<std::mutex> lock(mu_);
    return timeline_.query_latest_data(pal::host_monotonic_ns());
}

bool HostVsyncEngine::update_display_timing(const DisplayTimingSample& sample) {
    std::lock_guard<std::mutex> lock(mu_);
    if (override_refresh_num_ > 0) {
        return false;
    }
    const double prev_hz = timeline_.effective_refresh_hz();
    const uint32_t div = compute_cadence_divisor_locked(sample.refresh_num, sample.refresh_den);
    int64_t rearm_ns = 0;
    const int64_t now_ns = pal::host_monotonic_ns();

    bool need_rearm = timeline_.reconfigure_rate(
        sample.refresh_num, sample.refresh_den, div, now_ns, &rearm_ns);
    if (sample.kind != TimingSampleKind::Nominal) {
        source_kind_ = controlled_ ? VsyncSourceKind::Controlled : VsyncSourceKind::HostDisplay;
        if (timeline_.apply_display_sample(sample, now_ns, &rearm_ns)) {
            need_rearm = true;
        }
    }
    if (need_rearm && !controlled_ && !paused_ && initialized_.load(std::memory_order_acquire)) {
        arm_os_timer_locked(rearm_ns);
    }
    publish_display_config_locked();
    return std::abs(timeline_.effective_refresh_hz() - prev_hz) > 0.01;
}

void HostVsyncEngine::set_refresh_rate_override(uint32_t num, uint32_t den) {
    std::lock_guard<std::mutex> lock(mu_);
    if (num == 0 || den == 0) {
        override_refresh_num_ = 0;
        override_refresh_den_ = 1;
        return;
    }
    uint32_t s_num = 60;
    uint32_t s_den = 1;
    if (!sanitize_rate(num, den, &s_num, &s_den)) {
        return;
    }
    override_refresh_num_ = s_num;
    override_refresh_den_ = s_den;
    const uint32_t div = compute_cadence_divisor_locked(s_num, s_den);
    int64_t rearm_ns = 0;
    if (timeline_.reconfigure_rate(s_num, s_den, div, pal::host_monotonic_ns(), &rearm_ns)) {
        if (!controlled_ && !paused_ && initialized_.load(std::memory_order_acquire)) {
            arm_os_timer_locked(rearm_ns);
        }
    }
    publish_display_config_locked();
}

bool HostVsyncEngine::has_refresh_rate_override() const {
    std::lock_guard<std::mutex> lock(mu_);
    return override_refresh_num_ > 0;
}

void HostVsyncEngine::set_max_fps_cap(uint32_t max_fps) {
    std::lock_guard<std::mutex> lock(mu_);
    max_fps_cap_ = max_fps;
    const uint32_t div = compute_cadence_divisor_locked(timeline_.refresh_num(), timeline_.refresh_den());
    int64_t rearm_ns = 0;
    if (timeline_.reconfigure_rate(
            timeline_.refresh_num(), timeline_.refresh_den(), div, pal::host_monotonic_ns(), &rearm_ns)) {
        if (!controlled_ && !paused_ && initialized_.load(std::memory_order_acquire)) {
            arm_os_timer_locked(rearm_ns);
        }
    }
    publish_display_config_locked();
}

void HostVsyncEngine::set_paused(bool paused) {
    std::lock_guard<std::mutex> lock(mu_);
    if (paused_ == paused) return;
    paused_ = paused;
    last_display_pulse_ns_ = 0;
    if (paused_) {
        disarm_os_timer_locked();
        timeline_.cancel_arm();
    }
}

bool HostVsyncEngine::is_paused() const {
    std::lock_guard<std::mutex> lock(mu_);
    return paused_;
}

void HostVsyncEngine::signal_external_display_pulse(const DisplayTimingSample& sample) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_.load(std::memory_order_acquire) || controlled_ || paused_) return;
    if (override_refresh_num_ > 0) return;
    source_kind_ = VsyncSourceKind::HostDisplay;
    const double prev_eff_hz = timeline_.effective_refresh_hz();
    const uint32_t div = compute_cadence_divisor_locked(sample.refresh_num, sample.refresh_den);
    int64_t rearm_ns = 0;
    const int64_t now_ns = pal::host_monotonic_ns();
    FrameTelemetry::instance().trace_gap("display-link", last_display_pulse_ns_, now_ns);
    last_display_pulse_ns_ = now_ns;
    bool need_rearm =
        timeline_.reconfigure_rate(sample.refresh_num, sample.refresh_den, div, now_ns, &rearm_ns);
    if (timeline_.apply_display_sample(sample, now_ns, &rearm_ns)) {
        need_rearm = true;
    }
    if (need_rearm) {
        arm_os_timer_locked(rearm_ns);
    }
    const double new_eff_hz = timeline_.effective_refresh_hz();
    if (std::abs(new_eff_hz - prev_eff_hz) > 0.01) {
        pending_rate_notify_ = true;
        pending_rate_notify_hz_ = static_cast<float>(new_eff_hz);
    }
    publish_display_config_locked();
}

bool HostVsyncEngine::consume_pending_rate_notification(float* out_refresh_hz) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!pending_rate_notify_) return false;
    pending_rate_notify_ = false;
    if (out_refresh_hz) *out_refresh_hz = pending_rate_notify_hz_;
    return true;
}

double HostVsyncEngine::effective_refresh_hz() const {
    std::lock_guard<std::mutex> lock(mu_);
    return timeline_.effective_refresh_hz();
}

double HostVsyncEngine::display_refresh_hz() const {
    std::lock_guard<std::mutex> lock(mu_);
    return timeline_.display_refresh_hz();
}

int64_t HostVsyncEngine::frame_interval_ns() const {
    std::lock_guard<std::mutex> lock(mu_);
    return timeline_.frame_interval_ns();
}

uint32_t HostVsyncEngine::max_fps_cap() const {
    std::lock_guard<std::mutex> lock(mu_);
    return max_fps_cap_;
}

VsyncSourceKind HostVsyncEngine::source_kind() const {
    std::lock_guard<std::mutex> lock(mu_);
    return source_kind_;
}

}  // namespace artlet::gfx
