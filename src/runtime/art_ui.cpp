#include "platform/startup_trace.hpp"
#include "runtime/art_jni.hpp"

#include <chrono>
#include <cstring>

#include "graphics/frame_telemetry.hpp"
#include "graphics/host_vsync.hpp"

namespace artlet::runtime {

namespace {

// Fast full-frame 64-bit FNV-1a fingerprint over an RGBA framebuffer so IDLE_STABLE detects
// any visual-only change (including 1px cursors, ripples, opacity, blur, translation) even
// when semantics JSON is unchanged.
uint64_t compute_rgba_fingerprint(const uint8_t* pixels,
                                  uint32_t width,
                                  uint32_t height,
                                  uint32_t stride) {
    if (!pixels || width == 0 || height == 0 || stride < width * 4u) {
        return 0;
    }
    uint64_t hash = 14695981039346656037ULL;
    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    const size_t full_words = row_bytes / sizeof(uint64_t);
    const bool has_tail = (row_bytes % sizeof(uint64_t)) != 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * stride;
        for (size_t i = 0; i < full_words; ++i) {
            uint64_t word = 0;
            std::memcpy(&word, row + i * sizeof(uint64_t), sizeof(word));
            hash ^= word;
            hash *= 1099511628211ULL;
        }
        if (has_tail) {
            uint32_t tail = 0;
            std::memcpy(&tail, row + full_words * sizeof(uint64_t), sizeof(tail));
            hash ^= static_cast<uint64_t>(tail);
            hash *= 1099511628211ULL;
        }
    }
    hash ^= (static_cast<uint64_t>(width) << 32) | height;
    hash *= 1099511628211ULL;
    return hash;
}

uint64_t hash_string_fnv1a(const std::string& s) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : s) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::vector<UiNode> parse_tree_json(const std::string& tree_json) {
    std::vector<UiNode> out;
    json::Value parsed;
    if (!json::parse(tree_json, parsed) || !parsed.is_array()) {
        return out;
    }
    for (const auto& item : parsed.as_array()) {
        if (!item.is_object()) continue;
        UiNode node;
        node.node_id = item.get("nodeId").as_string();
        node.parent_id = item.get("parentId").as_string();
        node.test_tag = item.get("testTag").as_string();
        node.resource_id = item.get("resourceId").as_string();
        node.content_desc = item.get("contentDesc").as_string();
        node.hint = item.get("hint").as_string();
        node.class_name = item.get("className").as_string();
        node.role = item.get("role").as_string("view");
        node.text = item.get("text").as_string();
        node.enabled = item.get("enabled").as_bool(true);
        node.window_index = static_cast<int32_t>(item.get("windowIndex").as_int(0));
        node.clickable = item.get("clickable").as_bool(false);
        node.long_clickable = item.get("longClickable").as_bool(false);
        node.scrollable = item.get("scrollable").as_bool(false);
        node.focusable = item.get("focusable").as_bool(false);
        node.focused = item.get("focused").as_bool(false);
        node.editable = item.get("editable").as_bool(false);
        node.checkable = item.get("checkable").as_bool(false);
        node.checked = item.get("checked").as_bool(false);
        node.selected = item.get("selected").as_bool(false);
        node.password = item.get("password").as_bool(false);
        node.window_touchable = item.get("windowTouchable").as_bool(true);
        node.window_modal = item.get("windowModal").as_bool(false);
        if (item.has("bounds") && item.get("bounds").is_object()) {
            const auto& b = item.get("bounds");
            node.left = static_cast<int32_t>(b.get("left").as_int(0));
            node.top = static_cast<int32_t>(b.get("top").as_int(0));
            node.right = static_cast<int32_t>(b.get("right").as_int(0));
            node.bottom = static_cast<int32_t>(b.get("bottom").as_int(0));
        }
        if (item.has("actions") && item.get("actions").is_array()) {
            for (const auto& act : item.get("actions").as_array()) {
                std::string s = act.as_string();
                if (s == "click") node.clickable = true;
                else if (s == "long_click") node.long_clickable = true;
                else if (s == "scroll") node.scrollable = true;
                else if (s == "set_text") node.editable = true;
                if (!s.empty()) node.actions.push_back(std::move(s));
            }
        }
        out.push_back(std::move(node));
    }
    return out;
}

}  // namespace

bool ArtRuntimeBackend::on_java_commit_frame(gfx::SharedFrame frame,
                                             uint32_t width,
                                             uint32_t height,
                                             const std::string& tree_json,
                                             uint64_t committed_input_seq) {
    auto& tel = gfx::FrameTelemetry::instance();
    const bool diag = tel.enabled();
    const int64_t commit_enter_ns = diag ? pal::host_monotonic_ns() : 0;

    std::vector<UiNode> parsed_nodes;
    if (!tree_json.empty()) parsed_nodes = parse_tree_json(tree_json);
    const bool inspected = diag && !tree_json.empty();
    const int64_t parse_ns = inspected ? pal::host_monotonic_ns() - commit_enter_ns : 0;
    const uint64_t tree_hash = inspected ? hash_string_fnv1a(tree_json) : 0;

    uint64_t published_frame_id = 0;
    uint64_t published_root_gen = 0;
    uint64_t published_input_seq = 0;
    uint64_t published_fp = 0;
    int64_t lock_wait_ns = 0;
    int64_t pixel_copy_ns = 0;
    int64_t fp_ns = 0;
    {
        const int64_t lock_req_ns = diag ? pal::host_monotonic_ns() : 0;
        std::lock_guard<std::mutex> lock(mu_);
        const int64_t lock_acq_ns = diag ? pal::host_monotonic_ns() : 0;
        if (diag) lock_wait_ns = lock_acq_ns - lock_req_ns;

        if (!frame.rgba || width == 0 || height == 0 || width > 8192u || height > 8192u ||
            frame.rgba->size() != static_cast<size_t>(width) * height * 4u) {
            ++commit_failures_;
            if (diag) tel.clear_pending_frame_timing();
            return false;
        }
        if (!fb_.valid() || width != fb_.width() || height != fb_.height()) {
            if (!fb_.allocate(width, height, nullptr)) {
                ++commit_failures_;
                if (diag) tel.clear_pending_frame_timing();
                return false;
            }
            display_width_ = width;
            display_height_ = height;
        }
        const int64_t px_start_ns = diag ? pal::host_monotonic_ns() : 0;
        published_pixels_ = std::move(frame);
        if (diag) {
            const int64_t fp_start_ns = pal::host_monotonic_ns();
            pixel_copy_ns = fp_start_ns - px_start_ns;
            published_fp = compute_rgba_fingerprint(published_pixels_.pixels(), width, height, fb_.stride());
            last_frame_fingerprint_ = published_fp;
            fp_ns = pal::host_monotonic_ns() - fp_start_ns;
        } else {
            last_frame_fingerprint_.reset();
        }
        ++frame_id_;
        ++tree_version_;
        if (!pending_commit_seqs_.empty()) {
            mark_input_seqs_done_locked(pending_commit_seqs_.data(), pending_commit_seqs_.size());
            pending_commit_seqs_.clear();
        } else if (committed_input_seq > 0) {
            mark_input_seqs_done_locked(&committed_input_seq, 1);
        }
        if (!tree_json.empty()) record_inspection_locked(std::move(parsed_nodes));
        published_frame_id = frame_id_;
        artlet::startup::committed(frame_id_);
        published_root_gen = active_root_generation_;
        published_input_seq = committed_input_seq_;
    }
    if (diag) {
        const int64_t commit_done_ns = pal::host_monotonic_ns();
        tel.record_frame_commit(published_frame_id,
                                published_root_gen,
                                published_input_seq,
                                published_fp,
                                tree_hash,
                                gfx::RendererKindTag::Cpu,
                                commit_enter_ns,
                                parse_ns,
                                pixel_copy_ns,
                                fp_ns,
                                lock_wait_ns,
                                commit_done_ns);
    }
    cv_.notify_all();
    notify_frame_committed(published_frame_id);
    return true;
}

bool ArtRuntimeBackend::on_java_commit_rgba_frame(gfx::SharedFrame frame,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t stride_bytes,
                                                  const std::string& tree_json,
                                                  uint64_t committed_input_seq,
                                                  uint64_t root_generation,
                                                  uint64_t surface_id,
                                                  uint64_t surface_frame_number) {
    auto& tel = gfx::FrameTelemetry::instance();
    const bool diag = tel.enabled();
    const int64_t commit_enter_ns = diag ? pal::host_monotonic_ns() : 0;

    const bool defer_visual = diag && frame.is_metal();
    const uint8_t* rgba_pixels = diag && !defer_visual ? frame.pixels() : nullptr;
    if (!frame || (diag && !defer_visual && !rgba_pixels) ||
        width == 0 || height == 0 || stride_bytes != width * 4u ||
        (frame.rgba && frame.rgba->size() != static_cast<size_t>(stride_bytes) * height)) {
        std::lock_guard<std::mutex> lock(mu_);
        ++commit_failures_;
        if (diag) tel.clear_pending_frame_timing();
        return false;
    }
    const bool inspected = diag && !tree_json.empty();
    const int64_t parse_start_ns = inspected ? pal::host_monotonic_ns() : 0;
    std::vector<UiNode> parsed_nodes;
    if (!tree_json.empty()) parsed_nodes = parse_tree_json(tree_json);
    const int64_t parse_ns = inspected ? pal::host_monotonic_ns() - parse_start_ns : 0;
    // A Metal frame owns its IOSurface and readiness event. Presentation can
    // use the event directly while diagnostics wait on a separate thread.
    gfx::FrameTelemetry::ReadFingerprint deferred;
    if (defer_visual) {
        deferred = [frame, width, height, stride_bytes](
                const std::atomic_bool& cancel) -> std::optional<uint64_t> {
#ifdef __APPLE__
            if (!frame.metal->wait_until_ready(&cancel)) return std::nullopt;
#endif
            if (cancel.load()) return std::nullopt;
            const auto* pixels = frame.pixels();
            if (!pixels) return std::nullopt;
            return compute_rgba_fingerprint(pixels, width, height, stride_bytes);
        };
    }
    const uint64_t fingerprint = rgba_pixels
        ? compute_rgba_fingerprint(rgba_pixels, width, height, stride_bytes) : 0;
    const int64_t after_fp_ns = diag ? pal::host_monotonic_ns() : 0;
    const uint64_t tree_hash = inspected ? hash_string_fnv1a(tree_json) : 0;

    uint64_t published_frame_id = 0;
    uint64_t published_input_seq = 0;
    int64_t lock_wait_ns = 0;
    int64_t pixel_copy_ns = 0;
    {
        const int64_t lock_req_ns = diag ? pal::host_monotonic_ns() : 0;
        std::lock_guard<std::mutex> lock(mu_);
        const int64_t lock_acq_ns = diag ? pal::host_monotonic_ns() : 0;
        if (diag) lock_wait_ns = lock_acq_ns - lock_req_ns;

        if (active_window_renderer_ != "gpu" ||
            root_generation == 0 || root_generation != active_root_generation_ ||
            surface_id == 0 || surface_id != active_surface_id_ ||
            surface_frame_number == 0 || surface_frame_number <= last_accepted_gpu_frame_) {
            ++rejected_stale_frames_;
            if (diag) tel.clear_pending_frame_timing();
            return false;
        }
        if (width > 8192u || height > 8192u) {
            ++commit_failures_;
            if (diag) tel.clear_pending_frame_timing();
            return false;
        }
        if (!fb_.valid() || width != fb_.width() || height != fb_.height()) {
            if (!fb_.allocate(width, height, nullptr)) {
                ++commit_failures_;
                if (diag) tel.clear_pending_frame_timing();
                return false;
            }
            display_width_ = width;
            display_height_ = height;
        }
        const int64_t px_start_ns = diag ? pal::host_monotonic_ns() : 0;
#if defined(__APPLE__)
        if (frame.metal) {
            ++shared_metal_frames_;
            if (frame.metal->ready()) ++shared_event_frames_;
        }
#elif defined(__linux__)
        if (frame.window_image) {
            ++shared_egl_frames_;
        } else if (frame.is_dmabuf()) {
            ++shared_dmabuf_frames_;
        }
#endif
        published_pixels_ = std::move(frame);
        if (diag) pixel_copy_ns = pal::host_monotonic_ns() - px_start_ns;
        last_accepted_gpu_frame_ = surface_frame_number;
        if (rgba_pixels) last_frame_fingerprint_ = fingerprint;
        else last_frame_fingerprint_.reset();
        ++frame_id_;
        ++tree_version_;
        ++published_gpu_frames_;
        if (!pending_commit_seqs_.empty()) {
            mark_input_seqs_done_locked(pending_commit_seqs_.data(), pending_commit_seqs_.size());
            pending_commit_seqs_.clear();
        } else if (committed_input_seq > 0) {
            mark_input_seqs_done_locked(&committed_input_seq, 1);
        }
        if (!tree_json.empty()) record_inspection_locked(std::move(parsed_nodes));
        published_frame_id = frame_id_;
        artlet::startup::committed(frame_id_);
        published_input_seq = committed_input_seq_;
    }
    if (diag) {
        const int64_t commit_done_ns = pal::host_monotonic_ns();
        tel.record_frame_commit(published_frame_id,
                                root_generation,
                                published_input_seq,
                                fingerprint,
                                tree_hash,
                                gfx::RendererKindTag::Gpu,
                                commit_enter_ns,
                                parse_ns,
                                pixel_copy_ns,
                                after_fp_ns - commit_enter_ns - parse_ns,
                                lock_wait_ns,
                                commit_done_ns,
                                std::move(deferred));
    }
    cv_.notify_all();
    notify_frame_committed(published_frame_id);
    return true;
}

void ArtRuntimeBackend::mark_input_seqs_done_locked(const uint64_t* seqs, size_t count) {
    if (!seqs || count == 0) return;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t s = seqs[i];
        if (s > committed_input_seq_) {
            completed_input_seqs_.insert(s);
        }
    }
    while (!completed_input_seqs_.empty() &&
           *completed_input_seqs_.begin() == committed_input_seq_ + 1) {
        completed_input_seqs_.erase(completed_input_seqs_.begin());
        ++committed_input_seq_;
    }
}

void ArtRuntimeBackend::on_java_ack_input_seq(uint64_t input_seq) {
    if (input_seq == 0) return;
    on_java_ack_input_seqs(&input_seq, 1);
}

void ArtRuntimeBackend::on_java_ack_input_seqs(const uint64_t* seqs, size_t count) {
    if (!seqs || count == 0) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        mark_input_seqs_done_locked(seqs, count);
    }
    cv_.notify_all();
}

void ArtRuntimeBackend::on_java_set_pending_commit_input_seqs(const uint64_t* seqs, size_t count) {
    std::lock_guard<std::mutex> lock(mu_);
    pending_commit_seqs_.clear();
    if (seqs && count > 0) {
        pending_commit_seqs_.assign(seqs, seqs + count);
    }
}

void ArtRuntimeBackend::on_java_active_renderer_changed(const std::string& active_window_renderer,
                                                        uint64_t active_surface_id,
                                                        uint64_t active_root_generation) {
    std::lock_guard<std::mutex> lock(mu_);
    if (active_surface_id != active_surface_id_ || active_root_generation != active_root_generation_) {
        last_accepted_gpu_frame_ = 0;
    }
    active_window_renderer_ = active_window_renderer.empty() ? "none" : active_window_renderer;
    active_surface_id_ = active_surface_id;
    active_root_generation_ = active_root_generation;
}

void ArtRuntimeBackend::on_java_record_gpu_event(int32_t event_kind) {
    std::lock_guard<std::mutex> lock(mu_);
    switch (event_kind) {
        case 1:
            ++sync_dropped_frames_;
            break;
        case 2:
            ++redraw_requests_;
            break;
        case 3:
            ++commit_failures_;
            break;
        case 4:
            ++recovered_surface_losses_;
            break;
        case 5:
            ++rejected_stale_frames_;
            break;
        default:
            break;
    }
}

uint64_t ArtRuntimeBackend::last_frame_fingerprint() const {
    std::lock_guard<std::mutex> lock(mu_);
    // Keep the scan and cache fill under the publication lock. A later
    // commit cannot replace pixels halfway through the fingerprint.
    if (!last_frame_fingerprint_) {
        const auto* pixels = current_pixels_locked();
        if (!pixels) return 0;
        last_frame_fingerprint_ = compute_rgba_fingerprint(
            pixels, fb_.width(), fb_.height(), fb_.stride());
    }
    return *last_frame_fingerprint_;
}

artlet_status_t ArtRuntimeBackend::advance_clock(int64_t delta_ms, std::string* error) {
    if (delta_ms < 0) {
        if (error) *error = "delta_ms must be >= 0";
        return ARTLET_ERR_INVALID_ARG;
    }
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("advanceClockMs", "(J)Z", error);
    if (!mid) return ARTLET_ERR_EXECUTION;
    {
        std::lock_guard lock(mu_);
        clock_.advance_ns(delta_ms * 1'000'000LL);
    }
    jboolean ok = call.env->CallStaticBooleanMethod(call.cls, mid, static_cast<jlong>(delta_ms));
    if (call.exception("exception while advancing virtual clock", error)) return ARTLET_ERR_EXECUTION;
    if (!ok) {
        if (error) *error = "advanceClockMs failed or timed out";
        return ARTLET_ERR_TIMEOUT;
    }
    return ARTLET_OK;
}

std::vector<std::string> ArtRuntimeBackend::system_services() {
    std::string error;
    // Application.onCreate and Activity.onCreate can already invoke "service check".
    BootstrapCall call(*this, &error, BootstrapCall::Phase::AllowStartup);
    if (!call.env) return {};
    auto mid = call.method("listSystemServices", "()[Ljava/lang/String;", &error);
    if (!mid) return {};
    auto array = static_cast<jobjectArray>(call.env->CallStaticObjectMethod(call.cls, mid));
    if (call.exception("Cannot list guest services", &error) || !array) return {};
    std::vector<std::string> services;
    const auto count = call.env->GetArrayLength(array);
    for (jsize i = 0; i < count; ++i) {
        auto item = static_cast<jstring>(call.env->GetObjectArrayElement(array, i));
        if (!item) continue;
        services.push_back(art::to_string(call.env, item));
        call.env->DeleteLocalRef(item);
    }
    call.env->DeleteLocalRef(array);
    return services;
}

bool ArtRuntimeBackend::compatibility_report(json::Value* out, std::string* error) {
    BootstrapCall call(*this, error);
    if (!call.env) return false;
    auto mid = call.method("compatibilityReport", "()Ljava/lang/String;", error);
    if (!mid) return false;
    auto report = static_cast<jstring>(call.env->CallStaticObjectMethod(call.cls, mid));
    if (call.exception("Cannot capture APK compatibility report", error)) return false;
    std::string raw = art::to_string(call.env, report);
    if (report) call.env->DeleteLocalRef(report);
    return json::parse(raw, *out, error) && out->is_object();
}

artlet_status_t ArtRuntimeBackend::configure_network(int32_t online_mode,
                                                       int32_t latency_ms,
                                                       NetworkState* out_state,
                                                       std::string* error) {
    if (online_mode < -1 || online_mode > 1) {
        if (error) *error = "online_mode must be -1 (unchanged), 0 (offline), or 1 (online)";
        return ARTLET_ERR_INVALID_ARG;
    }
    if (latency_ms < -1 || latency_ms > 30000) {
        if (error) *error = "latency_ms must be -1 (unchanged) or between 0 and 30000";
        return ARTLET_ERR_INVALID_ARG;
    }
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("configureNetwork", "(II)Ljava/lang/String;", error);
    if (!mid) return ARTLET_ERR_EXECUTION;
    auto jres = static_cast<jstring>(call.env->CallStaticObjectMethod(
        call.cls, mid, static_cast<jint>(online_mode), static_cast<jint>(latency_ms)));
    if (call.exception("exception in ArtletBootstrap.configureNetwork", error)) {
        return ARTLET_ERR_EXECUTION;
    }
    std::string raw = art::to_string(call.env, jres);
    if (jres) call.env->DeleteLocalRef(jres);

    NetworkState st;
    const auto p1 = raw.find(':');
    const auto p2 = (p1 != std::string::npos) ? raw.find(':', p1 + 1) : std::string::npos;
    if (p1 != std::string::npos && p2 != std::string::npos) {
        st.online = (raw.substr(0, p1) == "1");
        st.latency_ms = static_cast<int32_t>(std::stoi(raw.substr(p1 + 1, p2 - p1 - 1)));
        st.transport = raw.substr(p2 + 1);
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        network_online_ = st.online;
        network_latency_ms_ = st.latency_ms;
    }
    if (out_state) *out_state = std::move(st);
    return ARTLET_OK;
}

artlet_status_t ArtRuntimeBackend::reload_device_config(std::string* out_summary,
                                                        std::string* error) {
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method("reloadDeviceConfig", "()Ljava/lang/String;", error);
    if (!mid) return ARTLET_ERR_EXECUTION;
    auto jres = static_cast<jstring>(call.env->CallStaticObjectMethod(call.cls, mid));
    if (call.exception("exception in ArtletBootstrap.reloadDeviceConfig", error)) {
        return ARTLET_ERR_EXECUTION;
    }
    std::string summary = art::to_string(call.env, jres);
    if (jres) call.env->DeleteLocalRef(jres);
    if (out_summary) *out_summary = std::move(summary);
    return ARTLET_OK;
}

artlet_status_t ArtRuntimeBackend::dump_tree(bool unmerged,
                                               std::vector<UiNode>* out_nodes,
                                               std::string* error) {
    SnapshotResult snap;
    auto status = snapshot(&snap, error, false, unmerged);
    if (status == ARTLET_OK && out_nodes) *out_nodes = std::move(snap.nodes);
    return status;
}

artlet_status_t ArtRuntimeBackend::wait_idle(artlet_idle_mode_t mode,
                                               uint64_t after_input,
                                               uint32_t timeout_ms,
                                               artlet_idle_report_t* out_report,
                                               std::string* error) {
    const uint32_t wait_ms = timeout_ms > 0 ? timeout_ms : 2000u;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    // Caller holds mu_ while publishing a consistent report.
    auto report = [&](bool idle, const std::string& reason) {
        last_idle_reason_ = reason;
        if (out_report) {
            out_report->is_idle = idle ? 1u : 0u;
            out_report->last_committed_frame = frame_id_;
            out_report->last_input_sequence = committed_input_seq_;
            out_report->reason = last_idle_reason_.c_str();
        }
        return ARTLET_OK;
    };
    uint64_t target = 0;
    {
        std::unique_lock lock(mu_);
        if (uncaught_error_count_) return report(false, "app_error: " + last_error_);
        if (!running_) return report(false, "not_running");
        target = after_input ? after_input : input_seq_;
        // When realtime presentation VSync is paused (e.g. minimized window after cancel_drag),
        // let control-driven Java waitIdle() synchronously pump and commit pending input instead
        // of timing out before reaching Java.
        if (!cv_.wait_until(lock, deadline, [this, target, mode] {
                return !running_ || uncaught_error_count_ || committed_input_seq_ >= target ||
                       (mode != ARTLET_IDLE_MAIN && gfx::HostVsyncEngine::instance().is_paused());
            })) {
            return report(false, "timeout_waiting_input_commit");
        }
        if (uncaught_error_count_) return report(false, "app_error: " + last_error_);
        if (!running_) return report(false, "not_running");
    }

    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    bool idle = false;
    std::string reason = "wait_idle_method_missing";
    if (auto mid = call.method("waitIdle", "(II)Ljava/lang/String;", nullptr)) {
        const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                deadline - std::chrono::steady_clock::now())
                                .count();
        const jint java_wait_ms = static_cast<jint>(std::max<int64_t>(50, rem_ms));
        auto value = static_cast<jstring>(call.env->CallStaticObjectMethod(
            call.cls, mid, static_cast<jint>(mode), java_wait_ms));
        if (call.exception("exception in waitIdle", nullptr)) {
            reason = "exception_in_wait_idle";
        } else {
            std::string result = art::to_string(call.env, value);
            if (value) call.env->DeleteLocalRef(value);
            const auto sep = result.find(':');
            if (sep != std::string::npos) {
                idle = result.substr(0, sep) == "1";
                reason = result.substr(sep + 1);
            } else {
                idle = true;
                reason = result.empty() ? "idle" : result;
            }
        }
    }
    std::unique_lock lock(mu_);
    if (uncaught_error_count_) return report(false, "app_error: " + last_error_);
    if (!running_) return report(false, "not_running");
    if (idle && committed_input_seq_ < target) {
        if (!cv_.wait_until(lock, deadline, [this, target] {
                return !running_ || uncaught_error_count_ || committed_input_seq_ >= target;
            })) {
            return report(false, "timeout_waiting_input_commit");
        }
        if (uncaught_error_count_) return report(false, "app_error: " + last_error_);
        if (!running_) return report(false, "not_running");
    }
    return report(idle, reason);
}

const uint8_t* ArtRuntimeBackend::current_pixels_locked() const {
    return published_pixels_ ? published_pixels_.pixels() : fb_.pixels();
}

bool ArtRuntimeBackend::copy_pixels_locked(SnapshotResult* out, std::string* error) {
    const auto* pixels = current_pixels_locked();
    if (!pixels) {
        if (error) *error = "Failed to read the committed GPU texture";
        return false;
    }
    out->shm_owner = pal::SharedMemory::create_immutable_copy(
        "artlet-art-snap", pixels, fb_.byte_size(), error);
    out->shm_fd = out->shm_owner.fd();
    return out->shm_owner.valid();
}

void ArtRuntimeBackend::record_inspection_locked(std::vector<UiNode> nodes) {
    // A later VSYNC may arrive before the RPC thread wakes. Freeze the pair
    // here, while the framebuffer and the captured semantics still agree.
    // A timed-out Java call can still finish. Only the matching, successful
    // synchronous request may make this tree eligible for subsequent reuse.
    inspection_valid_ = false;
    inspected_ = {};
    inspected_.meta.frame_id = frame_id_;
    inspected_.meta.tree_version = tree_version_;
    inspected_.meta.input_sequence = committed_input_seq_;
    inspected_.meta.timestamp_ns = clock_.monotonic_ns();
    inspected_.meta.buffer = fb_.descriptor();
    inspected_.nodes = std::move(nodes);
    inspected_.activity_name = activity_name_;
    inspection_error_.clear();
    if (inspect_pixels_) copy_pixels_locked(&inspected_, &inspection_error_);
    ++inspection_count_;
}

artlet_status_t ArtRuntimeBackend::snapshot(SnapshotResult* out_snapshot,
                                            std::string* error,
                                            bool include_pixels,
                                            bool unmerged) {
    return snapshot_with_timeout(out_snapshot, error, include_pixels, unmerged, 5000u);
}

artlet_status_t ArtRuntimeBackend::snapshot_with_timeout(SnapshotResult* out_snapshot,
                                                         std::string* error,
                                                         bool include_pixels,
                                                         bool unmerged,
                                                         uint32_t timeout_ms) {
    std::lock_guard serialize(inspection_mu_);
    uint64_t previous_capture;
    {
        std::lock_guard lock(mu_);
        if (!fb_.valid() || !running_) {
            if (error) *error = "live APK framebuffer not initialized";
            return ARTLET_ERR_EXECUTION;
        }
        // An application-only process has no view root. Its tree stays empty.
        if (!frame_id_ || (inspection_valid_ && inspected_.meta.frame_id == frame_id_ &&
                           inspected_unmerged_ == unmerged)) {
            *out_snapshot = {};
            out_snapshot->meta = inspected_.meta;
            out_snapshot->meta.buffer = fb_.descriptor();
            out_snapshot->meta.timestamp_ns = clock_.monotonic_ns();
            out_snapshot->nodes = inspected_.nodes;
            out_snapshot->activity_name = frame_id_ ? inspected_.activity_name : activity_name_;
            if (include_pixels && !copy_pixels_locked(out_snapshot, error)) return ARTLET_ERR_EXECUTION;
            return ARTLET_OK;
        }
        previous_capture = inspection_count_;
    }

    // Never hold mu_ across an outbound call. In particular, input handling
    // and the main Looper's frame commit both acquire it.
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto timed_mid = call.method("captureSnapshot", "(ZI)Z", nullptr);
    auto legacy_mid = timed_mid ? nullptr : call.method("captureSnapshot", "(Z)Z", error);
    if (!timed_mid && !legacy_mid) return ARTLET_ERR_EXECUTION;
    {
        std::lock_guard lock(mu_);
        inspect_pixels_ = include_pixels;
    }
    const jint wait_ms = static_cast<jint>(std::clamp<uint32_t>(timeout_ms > 0 ? timeout_ms : 5000u, 10u, 30000u));
    jboolean ok = timed_mid
        ? call.env->CallStaticBooleanMethod(call.cls, timed_mid, static_cast<jboolean>(unmerged), wait_ms)
        : call.env->CallStaticBooleanMethod(call.cls, legacy_mid, static_cast<jboolean>(unmerged));
    bool threw = call.exception("exception in captureSnapshot", error);
    std::lock_guard lock(mu_);
    inspect_pixels_ = false;
    if (threw || !ok || inspection_count_ == previous_capture) {
        if (error && !threw) *error = "inspection frame deferred or not committed";
        return ARTLET_ERR_EXECUTION;
    }
    inspection_valid_ = true;
    inspected_unmerged_ = unmerged;
    if (include_pixels && !inspected_.shm_owner.valid()) {
        if (error) *error = inspection_error_;
        return ARTLET_ERR_EXECUTION;
    }
    out_snapshot->meta = inspected_.meta;
    out_snapshot->nodes = inspected_.nodes;
    out_snapshot->activity_name = inspected_.activity_name;
    out_snapshot->shm_owner = std::move(inspected_.shm_owner);
    out_snapshot->shm_fd = out_snapshot->shm_owner.fd();
    return ARTLET_OK;
}

bool ArtRuntimeBackend::copy_frame_if_newer(uint64_t last_frame_id,
                                            uint64_t* out_frame_id,
                                            uint32_t* out_width,
                                            uint32_t* out_height,
                                            uint32_t* out_stride,
                                            std::vector<uint8_t>* out_rgba,
                                            gfx::SharedFrame* out_shared) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!fb_.valid() || frame_id_ == last_frame_id) {
        return false;
    }
    if (out_frame_id) *out_frame_id = frame_id_;
    if (out_width) *out_width = fb_.width();
    if (out_height) *out_height = fb_.height();
    if (out_stride) *out_stride = fb_.stride();
    if (out_shared) {
        *out_shared = published_pixels_;
        if (*out_shared) return true;
    }
    if (out_rgba) {
        const auto* pixels = current_pixels_locked();
        if (!pixels) return false;
        out_rgba->assign(pixels, pixels + fb_.byte_size());
    }
    return true;
}

}  // namespace artlet::runtime
