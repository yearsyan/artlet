#include "graphics/frame_telemetry.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <system_error>
#include <vector>

#include "platform/pal.hpp"

namespace artlet::gfx {

namespace {

const char* cause_name(uint32_t c) {
    switch (static_cast<FrameCause>(c)) {
        case FrameCause::RealtimeVsync:
            return "REALTIME_VSYNC";
        case FrameCause::ControlledPump:
            return "CONTROLLED_PUMP";
        case FrameCause::CtlGesturePump:
            return "CTL_GESTURE_PUMP";
        case FrameCause::CtlForcedCommit:
            return "CTL_FORCED_COMMIT";
        case FrameCause::WaitIdleForced:
            return "WAIT_IDLE_FORCED";
        case FrameCause::ActivityTransition:
            return "ACTIVITY_TRANSITION";
        case FrameCause::RendererRetry:
            return "RENDERER_RETRY";
        case FrameCause::InteractiveVsync:
            return "INTERACTIVE_VSYNC";
        case FrameCause::Unknown:
        default:
            return "UNKNOWN";
    }
}

const char* vsync_source_name(VsyncSourceTag tag) {
    switch (tag) {
        case VsyncSourceTag::Software:
            return "software";
        case VsyncSourceTag::Controlled:
            return "controlled";
        case VsyncSourceTag::HostDisplay:
            return "host_display";
        case VsyncSourceTag::Unknown:
        default:
            return "unknown";
    }
}

double percentile_sorted(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    if (sorted.size() == 1) return sorted.front();
    const double idx = p * static_cast<double>(sorted.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = std::min(sorted.size() - 1, lo + 1);
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

double round3(double v) {
    return std::round(v * 1000.0) / 1000.0;
}

json::Value dist_json(std::vector<double> values, bool include_cadence_extras = false, double threshold_ms = 17.0) {
    json::Value::Object obj;
    obj["count"] = static_cast<uint64_t>(values.size());
    if (values.empty()) {
        return json::Value(std::move(obj));
    }
    std::sort(values.begin(), values.end());
    double sum = std::accumulate(values.begin(), values.end(), 0.0);
    double mean = sum / static_cast<double>(values.size());
    obj["min"] = round3(values.front());
    obj["p50"] = round3(percentile_sorted(values, 0.50));
    obj["p95"] = round3(percentile_sorted(values, 0.95));
    obj["p99"] = round3(percentile_sorted(values, 0.99));
    obj["max"] = round3(values.back());
    obj["mean"] = round3(mean);
    if (include_cadence_extras) {
        uint64_t over = 0;
        for (double v : values) {
            if (v > threshold_ms) ++over;
        }
        obj["over17msCount"] = over;
        obj["over17msRatio"] = round3(static_cast<double>(over) / static_cast<double>(values.size()));
        obj["effectiveFps"] = mean > 0.001 ? round3(1000.0 / mean) : 0.0;
    }
    return json::Value(std::move(obj));
}

}  // namespace

FrameTelemetry& FrameTelemetry::instance() {
    static FrameTelemetry inst;
    return inst;
}

FrameTelemetry::FrameTelemetry() {
    window_start_ns_ = pal::host_monotonic_ns();
    if (const char* env = std::getenv("ARTLET_VSYNC_DIAG");
        env && (std::strcmp(env, "1") == 0 || std::strcmp(env, "true") == 0)) {
        enabled_.store(true, std::memory_order_release);
    }
}

FrameTelemetry::~FrameTelemetry() {
    shutdown();
}

void FrameTelemetry::shutdown() {
    std::lock_guard lifecycle(lifecycle_mu_);
    std::deque<VisualJob> retired;
    std::thread worker;
    {
        std::lock_guard lock(mu_);
        enabled_.store(false, std::memory_order_release);
        if (stopping_.exchange(true)) return;
        ++reset_generation_;
        visual_skipped_ += visual_pending_;
        visual_pending_ = 0;
        retired.swap(visual_jobs_);
        worker = std::move(visual_worker_);
    }
    visual_ready_.notify_one();
    if (worker.joinable()) worker.join();
}

void FrameTelemetry::set_fingerprint_locked(FrameSample& sample, uint64_t fingerprint) {
    sample.fingerprint = fingerprint;
    sample.visual_changed = !has_fingerprint_ || fingerprint != last_frame_fingerprint_;
    last_frame_fingerprint_ = fingerprint;
    has_fingerprint_ = true;
    if (sample.visual_changed) ++frames_visual_changed_;
}

void FrameTelemetry::process_visual_jobs() {
    for (;;) {
        VisualJob job;
        {
            std::unique_lock lock(mu_);
            visual_ready_.wait(lock, [&] { return stopping_ || !visual_jobs_.empty(); });
            if (stopping_) return;
            job = std::move(visual_jobs_.front());
            visual_jobs_.pop_front();
        }
        // Wait on the producer fence and read the retained image without holding
        // the telemetry mutex. A reset may start a new interval in the meantime.
        const int64_t start = pal::host_monotonic_ns();
        std::optional<uint64_t> fingerprint;
        try {
            fingerprint = job.read(stopping_);
        } catch (const std::exception&) {
            // A failed diagnostic read must not stop rendering.
        }
        const int64_t elapsed = pal::host_monotonic_ns() - start;
        std::lock_guard lock(mu_);
        if (job.generation != reset_generation_) continue;
        --visual_pending_;
        if (!fingerprint || job.index < frame_ring_.total - frame_ring_.count) {
            ++visual_skipped_;
            continue;
        }
        auto& frame = frame_ring_.data[job.index % kFrameRingCapacity];
        frame.fingerprint_ns = elapsed;
        set_fingerprint_locked(frame, *fingerprint);
        if (frame.visual_changed) stamp_inputs_locked(frame);
        for (size_t i = sdl_ring_.count; i > 0; --i) {
            auto& present = sdl_ring_.at_chronological(i - 1);
            if (present.frame_id < frame.frame_id) break;
            if (present.frame_id == frame.frame_id) present.visual_changed = frame.visual_changed;
        }
    }
}

void FrameTelemetry::set_enabled(bool enabled) {
    if (!enabled) return shutdown();
    std::lock_guard lifecycle(lifecycle_mu_);
    std::lock_guard lock(mu_);
    if (window_start_ns_ == 0) window_start_ns_ = pal::host_monotonic_ns();
    stopping_ = false;
    enabled_.store(true, std::memory_order_release);
}

uint64_t FrameTelemetry::reset() {
    std::deque<VisualJob> retired;
    std::lock_guard<std::mutex> lock(mu_);
    ++reset_generation_;
    retired.swap(visual_jobs_);
    visual_pending_ = visual_skipped_ = 0;
    has_fingerprint_ = false;
    window_start_ns_ = pal::host_monotonic_ns();
    vsync_missed_slots_total_ = 0;
    vsync_late_latches_total_ = 0;
    vsync_anomalies_total_ = 0;
    frames_visual_changed_ = 0;
    last_frame_fingerprint_ = 0;
    last_tree_hash_ = 0;
    frames_by_cause_.fill(0);
    sdl_new_frame_presents_ = 0;
    sdl_superseded_frames_total_ = 0;
    sdl_loop_wakeups_total_ = 0;
    sdl_timeout_wakeups_total_ = 0;
    sdl_event_wakeups_total_ = 0;
    sdl_frame_wakeups_total_ = 0;
    pending_frame_ = {};
    vsync_ring_.clear();
    frame_ring_.clear();
    sdl_ring_.clear();
    input_ring_.clear();
    return reset_generation_;
}

void FrameTelemetry::set_display_config(VsyncSourceTag source,
                                        double refresh_hz,
                                        int64_t frame_interval_ns,
                                        int64_t clock_offset_ns) {
    std::lock_guard<std::mutex> lock(mu_);
    vsync_source_ = source;
    if (refresh_hz > 1.0) display_refresh_hz_ = refresh_hz;
    if (frame_interval_ns > 0) frame_interval_ns_ = frame_interval_ns;
    clock_offset_ns_ = clock_offset_ns;
}

void FrameTelemetry::set_sdl_info(const std::string& video_driver,
                                  const std::string& renderer_name,
                                  int sdl_version,
                                  int vsync_requested,
                                  int vsync_actual) {
    std::lock_guard<std::mutex> lock(mu_);
    sdl_video_driver_ = video_driver;
    sdl_renderer_name_ = renderer_name;
    sdl_version_ = sdl_version;
    sdl_vsync_requested_ = vsync_requested;
    sdl_vsync_actual_ = vsync_actual;
}

void FrameTelemetry::record_vsync(const VsyncSample& sample) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);
    // A late traversal can join a pulse already sent to the render Looper.
    // Preserve the original dispatch time and count the display pulse once.
    if (sample.vsync_id && vsync_ring_.count) {
        auto& last = vsync_ring_.at_chronological(vsync_ring_.count - 1);
        if (last.vsync_id == sample.vsync_id && last.generation == sample.generation &&
            last.scheduled_ns == sample.scheduled_ns) {
            last.receiver_count += sample.receiver_count;
            ++vsync_late_latches_total_;
            return;
        }
    }
    vsync_ring_.push(sample);
    if (!(sample.flags & kVsyncFlagPumpedSync) && sample.scheduled_ns > 0 &&
        sample.request_ns >= sample.scheduled_ns) {
        ++vsync_late_latches_total_;
    }
    if (sample.missed_slots > 0) {
        vsync_missed_slots_total_ += static_cast<uint64_t>(sample.missed_slots);
    }
    if ((sample.flags & kVsyncFlagAnomaly) != 0) {
        ++vsync_anomalies_total_;
    }
}

void FrameTelemetry::record_vsync_anomaly(uint64_t count) {
    if (!enabled() || count == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    vsync_anomalies_total_ += count;
}

void FrameTelemetry::set_pending_frame_timing(const PendingFrameTiming& timing) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);
    pending_frame_ = timing;
    pending_frame_.valid = true;
}

void FrameTelemetry::clear_pending_frame_timing() {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);
    pending_frame_.valid = false;
}

void FrameTelemetry::record_frame_commit(uint64_t frame_id,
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
                                         ReadFingerprint deferred) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (stopping_) return;

    FrameSample rec;
    rec.frame_id = frame_id;
    rec.root_generation = root_generation;
    rec.committed_input_seq = committed_input_seq;
    rec.fingerprint = fingerprint;
    rec.tree_hash = tree_hash;
    rec.renderer_kind = static_cast<uint32_t>(renderer_kind);
    rec.commit_enter_ns = commit_enter_ns;
    rec.tree_parse_ns = tree_parse_ns;
    rec.pixel_copy_ns = pixel_copy_ns;
    rec.fingerprint_ns = fingerprint_ns;
    rec.lock_wait_ns = lock_wait_ns;
    rec.commit_done_ns = commit_done_ns;

    if (pending_frame_.valid) {
        rec.cause = pending_frame_.cause;
        rec.vsync_id = pending_frame_.vsync_id;
        rec.intended_vsync_ns = pending_frame_.intended_vsync_ns;
        rec.traversal_start_ns = pending_frame_.traversal_start_ns;
        rec.draw_start_ns = pending_frame_.draw_start_ns;
        rec.tree_dump_ns = pending_frame_.tree_dump_ns;
        pending_frame_.valid = false;
    }

    // Keep mixed CPU/GPU commits ordered. Bound retained images even when
    // a GPU fence stalls. A missing sample must not delay presentation.
    if (!deferred && visual_pending_ == 0) {
        set_fingerprint_locked(rec, fingerprint);
    } else {
        rec.fingerprint_ns = -1;
        constexpr uint64_t kMaxPendingVisuals = 3;
        if (!visual_worker_.joinable()) {
            try {
                visual_worker_ = std::thread(&FrameTelemetry::process_visual_jobs, this);
            } catch (const std::system_error&) {
                // Count a skipped sample if the host cannot start a worker.
            }
        }
        if (visual_worker_.joinable() && visual_pending_ < kMaxPendingVisuals) {
            if (!deferred) deferred = [fingerprint](const auto&) { return fingerprint; };
            visual_jobs_.push_back({reset_generation_, frame_ring_.total, std::move(deferred)});
            ++visual_pending_;
            visual_ready_.notify_one();
        } else {
            ++visual_skipped_;
        }
    }
    // A timing-only commit carries no inspection. Compare actual snapshots.
    if (tree_hash != 0) {
        rec.tree_changed = last_tree_hash_ != 0 && tree_hash != last_tree_hash_;
        last_tree_hash_ = tree_hash;
    }

    if (rec.cause < frames_by_cause_.size()) {
        ++frames_by_cause_[rec.cause];
    }

    // Back-annotate matching VSync sample with first observable traversal start.
    if (rec.vsync_id != 0 && rec.traversal_start_ns > 0 && vsync_ring_.count > 0) {
        const size_t lookback = std::min<size_t>(vsync_ring_.count, 16);
        for (size_t k = 0; k < lookback; ++k) {
            VsyncSample& vs = vsync_ring_.at_chronological(vsync_ring_.count - 1 - k);
            if (vs.vsync_id == rec.vsync_id) {
                if (vs.frame_start_ns == 0) {
                    vs.frame_start_ns = rec.traversal_start_ns;
                }
                break;
            }
        }
    }

    frame_ring_.push(rec);
    stamp_inputs_locked(rec);
}

void FrameTelemetry::stamp_inputs_locked(const FrameSample& frame) {
    const auto committed_input_seq = frame.committed_input_seq;
    const auto frame_id = frame.frame_id;
    const auto commit_done_ns = frame.commit_done_ns;

    // Complete ALL open InputSamples covered by this commit (do not break on newly stamped
    // coalesced inputs; only stop when encountering an input that was ALREADY fully stamped).
    if (committed_input_seq > 0 && input_ring_.count > 0) {
        const size_t lookback = std::min<size_t>(input_ring_.count, 64);
        for (size_t k = 0; k < lookback; ++k) {
            InputSample& in = input_ring_.at_chronological(input_ring_.count - 1 - k);
            if (in.input_seq == 0 || in.input_seq > committed_input_seq) continue;
            // A delayed fingerprint may describe an earlier visual response
            // than a tree change already seen by the commit thread.
            const bool already_done = in.first_commit_ns != 0 && in.first_visual_change_ns != 0 &&
                                      in.first_visual_change_ns <= commit_done_ns;
            if (already_done) {
                break;
            }
            if (in.first_commit_ns == 0) {
                in.first_commit_ns = commit_done_ns;
                in.first_commit_frame_id = frame_id;
            }
            if ((in.first_visual_change_ns == 0 || in.first_visual_change_ns > commit_done_ns) &&
                (frame.visual_changed || frame.tree_changed)) {
                in.first_visual_change_ns = commit_done_ns;
                in.first_visual_frame_id = frame_id;
            }
        }
    }
}

void FrameTelemetry::record_sdl_wakeup(SdlWakeReason reason) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);
    ++sdl_loop_wakeups_total_;
    switch (reason) {
        case SdlWakeReason::Timeout:
            ++sdl_timeout_wakeups_total_;
            break;
        case SdlWakeReason::InputOrWindowEvent:
            ++sdl_event_wakeups_total_;
            break;
        case SdlWakeReason::FrameCommit:
            ++sdl_frame_wakeups_total_;
            break;
    }
}

void FrameTelemetry::trace_gap(const char* phase, int64_t start_ns, int64_t end_ns) const {
    if (start_ns <= 0 || end_ns - start_ns < 50'000'000 || !enabled()) return;
    std::fprintf(stderr, "[Artlet][Frame] %s gap_us=%lld end_ns=%lld\n", phase,
                 static_cast<long long>((end_ns - start_ns) / 1000), static_cast<long long>(end_ns));
}

void FrameTelemetry::record_sdl_present(const SdlPresentSample& in_sample) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);

    SdlPresentSample sample = in_sample;
    if (sdl_ring_.count) {
        const auto& prev = sdl_ring_.at_chronological(sdl_ring_.count - 1);
        trace_gap("sdl-present", prev.present_return_ns, sample.present_return_ns);
    }
    if (sample.frame_id > 0 && frame_ring_.count > 0) {
        const size_t lookback = std::min<size_t>(frame_ring_.count, 64);
        for (size_t k = 0; k < lookback; ++k) {
            const FrameSample& fr = frame_ring_.at_chronological(frame_ring_.count - 1 - k);
            if (fr.frame_id == sample.frame_id) {
                if (sample.commit_done_ns == 0) sample.commit_done_ns = fr.commit_done_ns;
                sample.committed_input_seq = fr.committed_input_seq;
                sample.visual_changed = fr.visual_changed;
                break;
            }
        }
    }

    if (sample.new_frame) {
        ++sdl_new_frame_presents_;
        sdl_superseded_frames_total_ += sample.superseded_frames;
    }
    sdl_ring_.push(sample);

    if (sample.new_frame && sample.committed_input_seq > 0 && input_ring_.count > 0) {
        const size_t lookback = std::min<size_t>(input_ring_.count, 64);
        for (size_t k = 0; k < lookback; ++k) {
            InputSample& in = input_ring_.at_chronological(input_ring_.count - 1 - k);
            if (in.input_seq == 0 || in.input_seq > sample.committed_input_seq) continue;
            if (in.first_sdl_present_return_ns != 0) {
                break;
            }
            in.first_sdl_present_return_ns = sample.present_return_ns;
            in.first_sdl_frame_id = sample.frame_id;
        }
    }
}

void FrameTelemetry::record_input_received(uint64_t input_seq,
                                           InputSourceTag source,
                                           InputKindTag kind,
                                           int64_t received_ns) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);
    InputSample rec;
    rec.input_seq = input_seq;
    rec.source = static_cast<uint32_t>(source);
    rec.kind = static_cast<uint32_t>(kind);
    rec.received_ns = received_ns;
    input_ring_.push(rec);
}

void FrameTelemetry::record_input_dispatched(uint64_t input_seq, int64_t dispatched_ns) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (input_ring_.count == 0) return;
    const size_t lookback = std::min<size_t>(input_ring_.count, 32);
    for (size_t k = 0; k < lookback; ++k) {
        InputSample& in = input_ring_.at_chronological(input_ring_.count - 1 - k);
        if (in.input_seq == input_seq) {
            in.dispatched_ns = dispatched_ns;
            break;
        }
    }
}

json::Value FrameTelemetry::build_stats_json(bool include_samples) const {
    std::lock_guard<std::mutex> lock(mu_);
    const int64_t now_ns = pal::host_monotonic_ns();
    const double window_ms = (now_ns > window_start_ns_)
                                 ? static_cast<double>(now_ns - window_start_ns_) / 1e6
                                 : 0.0;

    json::Value::Object root;
    root["enabled"] = enabled_.load(std::memory_order_relaxed);
    root["resetGeneration"] = reset_generation_;
    root["windowDurationMs"] = round3(window_ms);

    // Display & VSync config
    {
        json::Value::Object disp;
        disp["vsyncSource"] = vsync_source_name(vsync_source_);
        disp["refreshHz"] = round3(display_refresh_hz_);
        disp["frameIntervalNs"] = frame_interval_ns_;
        disp["clockOffsetNs"] = clock_offset_ns_;
        root["display"] = json::Value(std::move(disp));
    }

    // VSync statistics
    {
        std::vector<double> dev_ms;
        std::vector<double> wake_to_disp_ms;
        std::vector<double> request_to_disp_ms;
        std::vector<double> disp_to_frame_ms;
        std::vector<double> interval_ms;

        // Longest continuous non-pumped VSync streak for drift analysis.
        // Any synchronous pump or idle pause between requests breaks the streak cleanly.
        size_t best_streak_len = 0;
        int64_t best_first_disp = 0;
        int64_t best_second_disp = 0;
        int64_t best_last_disp = 0;
        size_t cur_streak_len = 0;
        int64_t cur_first_disp = 0;
        int64_t cur_second_disp = 0;
        int64_t prev_rt_disp = 0;
        uint64_t prev_gen = 0;
        const int64_t idle_req_gap_ns = std::max<int64_t>(35'000'000LL, frame_interval_ns_ * 2);

        for (size_t i = 0; i < vsync_ring_.count; ++i) {
            const auto& v = vsync_ring_.at_chronological(i);
            const bool pumped = (v.flags & kVsyncFlagPumpedSync) != 0;
            if (pumped) {
                prev_rt_disp = 0;
                cur_streak_len = 0;
                prev_gen = 0;
            }
            if (!pumped && v.scheduled_ns > 0 && v.dispatch_ns > 0) {
                dev_ms.push_back(static_cast<double>(v.dispatch_ns - v.scheduled_ns) / 1e6);
            }
            if (!pumped && v.wake_ns > 0 && v.dispatch_ns >= v.wake_ns) {
                wake_to_disp_ms.push_back(static_cast<double>(v.dispatch_ns - v.wake_ns) / 1e6);
            }
            if (!pumped && v.request_ns > 0 && v.dispatch_ns >= v.request_ns) {
                request_to_disp_ms.push_back(static_cast<double>(v.dispatch_ns - v.request_ns) / 1e6);
            }
            if (v.frame_start_ns > 0 && v.dispatch_ns > 0 && v.frame_start_ns >= v.dispatch_ns) {
                disp_to_frame_ms.push_back(static_cast<double>(v.frame_start_ns - v.dispatch_ns) / 1e6);
            }
            if (!pumped && v.dispatch_ns > 0) {
                if (prev_rt_disp > 0) {
                    const int64_t dt = v.dispatch_ns - prev_rt_disp;
                    const bool idle_gap =
                        (v.request_ns > 0 && (v.request_ns - prev_rt_disp) > idle_req_gap_ns);
                    const bool gen_changed = (v.generation != 0 && prev_gen != 0 && v.generation != prev_gen);
                    const bool skipped = (v.missed_slots > 0);
                    if (dt > 0 && dt < 100'000'000LL && !idle_gap) {
                        interval_ms.push_back(static_cast<double>(dt) / 1e6);
                    }
                    if (dt > 0 && dt < 100'000'000LL && !idle_gap && !gen_changed && !skipped) {
                        ++cur_streak_len;
                        if (cur_streak_len == 2) {
                            cur_second_disp = v.dispatch_ns;
                        }
                        if (cur_streak_len > best_streak_len) {
                            best_streak_len = cur_streak_len;
                            best_first_disp = cur_first_disp;
                            best_second_disp = cur_second_disp;
                            best_last_disp = v.dispatch_ns;
                        }
                    } else {
                        cur_streak_len = 1;
                        cur_first_disp = v.dispatch_ns;
                        cur_second_disp = 0;
                    }
                } else {
                    cur_streak_len = 1;
                    cur_first_disp = v.dispatch_ns;
                    cur_second_disp = 0;
                }
                prev_rt_disp = v.dispatch_ns;
                prev_gen = v.generation;
            }
        }

        json::Value::Object vo;
        vo["total"] = vsync_ring_.total;
        vo["stored"] = static_cast<uint64_t>(vsync_ring_.count);
        vo["overwritten"] = vsync_ring_.overwritten;
        vo["missedSlotsTotal"] = vsync_missed_slots_total_;
        vo["lateLatchesTotal"] = vsync_late_latches_total_;
        vo["requestToDispatchMs"] = dist_json(std::move(request_to_disp_ms));
        vo["anomaliesTotal"] = vsync_anomalies_total_;
        vo["dispatchDeviationMs"] = dist_json(std::move(dev_ms));
        vo["wakeToDispatchMs"] = dist_json(std::move(wake_to_disp_ms));
        vo["dispatchToTraversalStartMs"] = dist_json(std::move(disp_to_frame_ms));
        vo["intervalMs"] = dist_json(std::move(interval_ms), /*include_cadence_extras=*/true);

        json::Value::Object drift;
        drift["longestStreakCount"] = static_cast<uint64_t>(best_streak_len);
        if (best_streak_len >= 2 && best_last_disp > best_first_disp) {
            // Skip frame 0 of the streak when >= 4 frames so an initial post-RPC dispatch offset
            // does not masquerade as steady-state clock drift.
            const bool use_interior = (best_streak_len >= 4 && best_second_disp > 0 && best_last_disp > best_second_disp);
            const int64_t span_start = use_interior ? best_second_disp : best_first_disp;
            const size_t span_steps = use_interior ? (best_streak_len - 2) : (best_streak_len - 1);
            const double actual_span_ms = static_cast<double>(best_last_disp - span_start) / 1e6;
            const double nominal_span_ms =
                static_cast<double>(span_steps) * static_cast<double>(frame_interval_ns_) / 1e6;
            const double cum_drift_ms = actual_span_ms - nominal_span_ms;
            drift["actualSpanMs"] = round3(actual_span_ms);
            drift["nominalSpanMs"] = round3(nominal_span_ms);
            drift["cumulativeDriftMs"] = round3(cum_drift_ms);
            drift["driftRateMsPerSec"] =
                actual_span_ms > 1.0 ? round3(cum_drift_ms / (actual_span_ms / 1000.0)) : 0.0;
        }
        vo["timelineDrift"] = json::Value(std::move(drift));
        root["vsync"] = json::Value(std::move(vo));
    }

    // Frame commit statistics
    {
        std::vector<double> commit_int_all;
        std::vector<double> commit_int_vsync;
        std::vector<double> work_all;
        std::vector<double> work_vsync;
        std::vector<double> trav_ms;
        std::vector<double> draw_sync_ms;
        std::vector<double> tree_dump_ms;
        std::vector<double> tree_parse_ms;
        std::vector<double> pixel_copy_ms;
        std::vector<double> fp_ms;
        std::vector<double> lock_wait_ms;
        std::vector<double> native_commit_ms;

        int64_t prev_commit_all = 0;
        int64_t prev_commit_vsync = 0;

        for (size_t i = 0; i < frame_ring_.count; ++i) {
            const auto& f = frame_ring_.at_chronological(i);
            const bool is_rt_vsync =
                (f.cause == static_cast<uint32_t>(FrameCause::RealtimeVsync) ||
                 f.cause == static_cast<uint32_t>(FrameCause::InteractiveVsync));

            if (f.commit_done_ns > 0) {
                if (prev_commit_all > 0) {
                    const int64_t dt = f.commit_done_ns - prev_commit_all;
                    if (dt > 0 && dt < 100'000'000LL) {
                        commit_int_all.push_back(static_cast<double>(dt) / 1e6);
                    }
                }
                prev_commit_all = f.commit_done_ns;

                if (is_rt_vsync) {
                    if (prev_commit_vsync > 0) {
                        const int64_t dt = f.commit_done_ns - prev_commit_vsync;
                        if (dt > 0 && dt < 100'000'000LL) {
                            commit_int_vsync.push_back(static_cast<double>(dt) / 1e6);
                        }
                    }
                    prev_commit_vsync = f.commit_done_ns;
                } else {
                    // Break real-time VSync cadence streak when a synchronous pump/forced commit intervenes.
                    prev_commit_vsync = 0;
                }
            }

            if (f.traversal_start_ns > 0 && f.commit_done_ns >= f.traversal_start_ns) {
                double w = static_cast<double>(f.commit_done_ns - f.traversal_start_ns) / 1e6;
                work_all.push_back(w);
                if (is_rt_vsync) work_vsync.push_back(w);
            }
            if (f.traversal_start_ns > 0 && f.draw_start_ns >= f.traversal_start_ns) {
                trav_ms.push_back(static_cast<double>(f.draw_start_ns - f.traversal_start_ns) / 1e6);
            }
            if (f.draw_start_ns > 0 && f.commit_enter_ns >= f.draw_start_ns) {
                int64_t raw = (f.commit_enter_ns - f.draw_start_ns) - std::max<int64_t>(0, f.tree_dump_ns);
                if (raw < 0) raw = 0;
                draw_sync_ms.push_back(static_cast<double>(raw) / 1e6);
            }
            if (f.tree_dump_ns >= 0 && f.traversal_start_ns > 0) {
                tree_dump_ms.push_back(static_cast<double>(f.tree_dump_ns) / 1e6);
            }
            if (f.tree_parse_ns >= 0) {
                tree_parse_ms.push_back(static_cast<double>(f.tree_parse_ns) / 1e6);
            }
            if (f.pixel_copy_ns >= 0) {
                pixel_copy_ms.push_back(static_cast<double>(f.pixel_copy_ns) / 1e6);
            }
            if (f.fingerprint_ns >= 0) {
                fp_ms.push_back(static_cast<double>(f.fingerprint_ns) / 1e6);
            }
            if (f.lock_wait_ns >= 0) {
                lock_wait_ms.push_back(static_cast<double>(f.lock_wait_ns) / 1e6);
            }
            if (f.commit_enter_ns > 0 && f.commit_done_ns >= f.commit_enter_ns) {
                native_commit_ms.push_back(static_cast<double>(f.commit_done_ns - f.commit_enter_ns) / 1e6);
            }
        }

        json::Value::Object fo;
        fo["total"] = frame_ring_.total;
        fo["stored"] = static_cast<uint64_t>(frame_ring_.count);
        fo["overwritten"] = frame_ring_.overwritten;
        fo["visualChangedTotal"] = frames_visual_changed_;
        fo["visualPending"] = visual_pending_;
        fo["visualSkippedTotal"] = visual_skipped_;
        {
            json::Value::Object by_cause;
            for (size_t c = 0; c < frames_by_cause_.size(); ++c) {
                if (frames_by_cause_[c] > 0) {
                    by_cause[cause_name(static_cast<uint32_t>(c))] = frames_by_cause_[c];
                }
            }
            fo["byCause"] = json::Value(std::move(by_cause));
        }
        fo["commitIntervalAllMs"] = dist_json(std::move(commit_int_all), /*include_cadence_extras=*/true);
        fo["commitIntervalVsyncMs"] = dist_json(std::move(commit_int_vsync), /*include_cadence_extras=*/true);
        fo["frameWorkAllMs"] = dist_json(std::move(work_all));
        fo["frameWorkVsyncMs"] = dist_json(std::move(work_vsync));
        fo["traversalMs"] = dist_json(std::move(trav_ms));
        fo["drawAndSyncMs"] = dist_json(std::move(draw_sync_ms));
        fo["treeDumpMs"] = dist_json(std::move(tree_dump_ms));
        fo["treeParseMs"] = dist_json(std::move(tree_parse_ms));
        fo["pixelCopyMs"] = dist_json(std::move(pixel_copy_ms));
        fo["fingerprintMs"] = dist_json(std::move(fp_ms));
        fo["commitLockWaitMs"] = dist_json(std::move(lock_wait_ms));
        fo["nativeCommitMs"] = dist_json(std::move(native_commit_ms));
        root["frames"] = json::Value(std::move(fo));
    }

    // SDL presentation statistics
    {
        std::vector<double> commit_to_wake_ms;
        std::vector<double> copy_ms;
        std::vector<double> upload_ms;
        std::vector<double> present_ret_ms;
        std::vector<double> commit_to_present_ms;
        std::vector<double> present_int_ms;

        int64_t prev_present = 0;
        for (size_t i = 0; i < sdl_ring_.count; ++i) {
            const auto& s = sdl_ring_.at_chronological(i);
            if (s.new_frame && s.commit_done_ns > 0 && s.wake_received_ns >= s.commit_done_ns) {
                commit_to_wake_ms.push_back(static_cast<double>(s.wake_received_ns - s.commit_done_ns) / 1e6);
            }
            if (s.copy_start_ns > 0 && s.copy_end_ns >= s.copy_start_ns) {
                copy_ms.push_back(static_cast<double>(s.copy_end_ns - s.copy_start_ns) / 1e6);
            }
            if (s.upload_start_ns > 0 && s.upload_end_ns >= s.upload_start_ns) {
                upload_ms.push_back(static_cast<double>(s.upload_end_ns - s.upload_start_ns) / 1e6);
            }
            if (s.present_start_ns > 0 && s.present_return_ns >= s.present_start_ns) {
                present_ret_ms.push_back(static_cast<double>(s.present_return_ns - s.present_start_ns) / 1e6);
            }
            if (s.new_frame && s.commit_done_ns > 0 && s.present_return_ns >= s.commit_done_ns) {
                commit_to_present_ms.push_back(
                    static_cast<double>(s.present_return_ns - s.commit_done_ns) / 1e6);
            }
            if (s.new_frame && s.present_return_ns > 0) {
                if (prev_present > 0) {
                    const int64_t dt = s.present_return_ns - prev_present;
                    if (dt > 0 && dt < 100'000'000LL) {
                        present_int_ms.push_back(static_cast<double>(dt) / 1e6);
                    }
                }
                prev_present = s.present_return_ns;
            }
        }

        json::Value::Object so;
        so["videoDriver"] = sdl_video_driver_;
        so["rendererName"] = sdl_renderer_name_;
        so["sdlVersion"] = static_cast<int64_t>(sdl_version_);
        so["vsyncRequested"] = static_cast<int64_t>(sdl_vsync_requested_);
        so["vsyncActual"] = static_cast<int64_t>(sdl_vsync_actual_);
        so["presentsTotal"] = sdl_ring_.total;
        so["newFramePresents"] = sdl_new_frame_presents_;
        so["supersededFramesTotal"] = sdl_superseded_frames_total_;
        so["overwritten"] = sdl_ring_.overwritten;
        so["loopWakeupsTotal"] = sdl_loop_wakeups_total_;
        so["timeoutWakeupsTotal"] = sdl_timeout_wakeups_total_;
        so["eventWakeupsTotal"] = sdl_event_wakeups_total_;
        so["frameWakeupsTotal"] = sdl_frame_wakeups_total_;
        so["commitToWakeMs"] = dist_json(std::move(commit_to_wake_ms));
        so["copyMs"] = dist_json(std::move(copy_ms));
        so["uploadMs"] = dist_json(std::move(upload_ms));
        so["presentReturnMs"] = dist_json(std::move(present_ret_ms));
        so["commitToPresentReturnMs"] = dist_json(std::move(commit_to_present_ms));
        so["presentIntervalMs"] = dist_json(std::move(present_int_ms), /*include_cadence_extras=*/true);
        root["sdl"] = json::Value(std::move(so));
    }

    // Input latency statistics
    {
        std::vector<double> recv_to_disp_ms;
        std::vector<double> recv_to_commit_ms;
        std::vector<double> recv_to_visual_ms;
        std::vector<double> recv_to_sdl_ms;

        for (size_t i = 0; i < input_ring_.count; ++i) {
            const auto& in = input_ring_.at_chronological(i);
            if (in.received_ns <= 0) continue;
            if (in.dispatched_ns >= in.received_ns) {
                recv_to_disp_ms.push_back(static_cast<double>(in.dispatched_ns - in.received_ns) / 1e6);
            }
            if (in.first_commit_ns >= in.received_ns) {
                recv_to_commit_ms.push_back(static_cast<double>(in.first_commit_ns - in.received_ns) / 1e6);
            }
            if (in.first_visual_change_ns >= in.received_ns) {
                recv_to_visual_ms.push_back(
                    static_cast<double>(in.first_visual_change_ns - in.received_ns) / 1e6);
            }
            if (in.first_sdl_present_return_ns >= in.received_ns) {
                recv_to_sdl_ms.push_back(
                    static_cast<double>(in.first_sdl_present_return_ns - in.received_ns) / 1e6);
            }
        }

        json::Value::Object io;
        io["total"] = input_ring_.total;
        io["stored"] = static_cast<uint64_t>(input_ring_.count);
        io["overwritten"] = input_ring_.overwritten;
        io["receivedToDispatchedMs"] = dist_json(std::move(recv_to_disp_ms));
        io["receivedToFirstCommitMs"] = dist_json(std::move(recv_to_commit_ms));
        io["receivedToFirstVisualChangeMs"] = dist_json(std::move(recv_to_visual_ms));
        io["receivedToSdlPresentReturnMs"] = dist_json(std::move(recv_to_sdl_ms));
        root["input"] = json::Value(std::move(io));
    }

    if (include_samples) {
        json::Value::Array vs_arr;
        for (size_t i = 0; i < vsync_ring_.count; ++i) {
            const auto& v = vsync_ring_.at_chronological(i);
            json::Value::Object o;
            o["gen"] = v.generation;
            o["slot"] = v.slot;
            o["vsyncId"] = v.vsync_id;
            o["requestNs"] = v.request_ns;
            o["scheduledNs"] = v.scheduled_ns;
            o["wakeNs"] = v.wake_ns;
            o["dispatchNs"] = v.dispatch_ns;
            o["frameStartNs"] = v.frame_start_ns;
            o["missedSlots"] = v.missed_slots;
            o["receivers"] = static_cast<uint64_t>(v.receiver_count);
            o["flags"] = static_cast<uint64_t>(v.flags);
            vs_arr.emplace_back(std::move(o));
        }
        root["vsyncSamples"] = json::Value(std::move(vs_arr));

        json::Value::Array fr_arr;
        for (size_t i = 0; i < frame_ring_.count; ++i) {
            const auto& f = frame_ring_.at_chronological(i);
            json::Value::Object o;
            o["frameId"] = f.frame_id;
            o["vsyncId"] = f.vsync_id;
            o["cause"] = cause_name(f.cause);
            o["renderer"] = (f.renderer_kind == 2) ? "gpu" : "cpu";
            o["intendedVsyncNs"] = f.intended_vsync_ns;
            o["traversalStartNs"] = f.traversal_start_ns;
            o["drawStartNs"] = f.draw_start_ns;
            o["commitEnterNs"] = f.commit_enter_ns;
            o["commitDoneNs"] = f.commit_done_ns;
            o["treeDumpNs"] = f.tree_dump_ns;
            o["treeParseNs"] = f.tree_parse_ns;
            o["pixelCopyNs"] = f.pixel_copy_ns;
            o["fingerprintNs"] = f.fingerprint_ns;
            o["lockWaitNs"] = f.lock_wait_ns;
            o["visualSampled"] = f.fingerprint_ns >= 0;
            o["visualChanged"] = (f.visual_changed != 0);
            o["inputSeq"] = f.committed_input_seq;
            fr_arr.emplace_back(std::move(o));
        }
        root["frameSamples"] = json::Value(std::move(fr_arr));
    }

    return json::Value(std::move(root));
}

}  // namespace artlet::gfx
