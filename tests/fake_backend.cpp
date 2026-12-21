#include "fake_backend.hpp"

#include <cstring>

namespace artlet::tests {

artlet_status_t FakeBackend::start(const artlet_runtime_config_t& config, std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    uint32_t w = config.display_width > 0 ? config.display_width : runtime::kDefaultDisplayWidth;
    uint32_t h = config.display_height > 0 ? config.display_height : runtime::kDefaultDisplayHeight;
    if (!fb_.allocate(w, h, error)) {
        return ARTLET_ERR_RUNTIME_INIT;
    }
    logical_uid_ = config.logical_uid >= 10000u ? config.logical_uid : 10000u;
    target_path_ = config.target_path ? config.target_path : "";
    clock_.reset(config.clock_mode);
    counter_ = 0;
    touch_active_ = false;
    touch_down_x_ = 0;
    touch_down_y_ = 0;
    frame_id_ = 0;
    tree_version_ = 1;
    input_seq_ = 0;
    running_ = true;
    render_locked();
    return ARTLET_OK;
}

void FakeBackend::stop() {
    std::lock_guard<std::mutex> lock(mu_);
    running_ = false;
}

std::vector<runtime::UiNode> FakeBackend::build_nodes_locked() const {
    const int32_t w = static_cast<int32_t>(fb_.width());
    const int32_t margin = w / 8;
    const int32_t btn_right = w - margin;

    std::vector<runtime::UiNode> nodes;
    nodes.push_back(runtime::UiNode{
        .node_id = "fake:1",
        .test_tag = "title",
        .role = "heading",
        .text = "ARTLET TEST",
        .left = 0,
        .top = 0,
        .right = w,
        .bottom = 120,
        .enabled = true,
        .actions = {},
    });
    nodes.push_back(runtime::UiNode{
        .node_id = "fake:2",
        .test_tag = "count",
        .role = "text",
        .text = "COUNT: " + std::to_string(counter_),
        .left = margin,
        .top = 240,
        .right = btn_right,
        .bottom = 380,
        .enabled = true,
        .actions = {},
    });
    nodes.push_back(runtime::UiNode{
        .node_id = "fake:3",
        .test_tag = "increment",
        .role = "button",
        .text = "INCREMENT",
        .left = margin,
        .top = 460,
        .right = btn_right,
        .bottom = 580,
        .enabled = true,
        .actions = {"click"},
    });
    nodes.push_back(runtime::UiNode{
        .node_id = "fake:4",
        .test_tag = "reset",
        .role = "button",
        .text = "RESET",
        .left = margin,
        .top = 620,
        .right = btn_right,
        .bottom = 720,
        .enabled = true,
        .actions = {"click"},
    });
    return nodes;
}

void FakeBackend::render_locked() {
    fb_.clear({18, 22, 32, 255});
    auto nodes = build_nodes_locked();
    fb_.fill_rect(nodes[0].left, nodes[0].top, nodes[0].right - nodes[0].left,
                  nodes[0].bottom - nodes[0].top, {32, 64, 128, 255});
    fb_.draw_text(32, 46, 4, nodes[0].text, {245, 248, 255, 255});

    fb_.fill_rect(nodes[1].left, nodes[1].top, nodes[1].right - nodes[1].left,
                  nodes[1].bottom - nodes[1].top, {30, 38, 54, 255});
    fb_.draw_rect_border(nodes[1].left, nodes[1].top, nodes[1].right - nodes[1].left,
                         nodes[1].bottom - nodes[1].top, 3, {90, 140, 220, 255});
    fb_.draw_text(nodes[1].left + 32, nodes[1].top + 52, 5, nodes[1].text, {255, 255, 255, 255});

    fb_.fill_rect(nodes[2].left, nodes[2].top, nodes[2].right - nodes[2].left,
                  nodes[2].bottom - nodes[2].top, {42, 168, 96, 255});
    fb_.draw_text(nodes[2].left + 48, nodes[2].top + 44, 4, nodes[2].text, {255, 255, 255, 255});

    fb_.fill_rect(nodes[3].left, nodes[3].top, nodes[3].right - nodes[3].left,
                  nodes[3].bottom - nodes[3].top, {168, 62, 62, 255});
    fb_.draw_text(nodes[3].left + 48, nodes[3].top + 36, 4, nodes[3].text, {255, 255, 255, 255});

    ++frame_id_;
}

artlet_status_t FakeBackend::tap(int32_t x, int32_t y, uint64_t* out_input_seq, std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    ++input_seq_;
    for (const auto& n : build_nodes_locked()) {
        if (x >= n.left && x < n.right && y >= n.top && y < n.bottom) {
            if (n.test_tag == "increment") {
                ++counter_;
                ++tree_version_;
                render_locked();
            } else if (n.test_tag == "reset") {
                counter_ = 0;
                ++tree_version_;
                render_locked();
            }
            break;
        }
    }
    if (out_input_seq) *out_input_seq = input_seq_;
    return ARTLET_OK;
}

artlet_status_t FakeBackend::tap_tag(const std::string& tag, uint64_t* out_input_seq, std::string* error) {
    int32_t cx = -1, cy = -1;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) {
            if (error) *error = "backend is not running";
            return ARTLET_ERR_EXECUTION;
        }
        for (const auto& n : build_nodes_locked()) {
            if (n.test_tag == tag) {
                cx = (n.left + n.right) / 2;
                cy = (n.top + n.bottom) / 2;
                break;
            }
        }
    }
    if (cx < 0) {
        if (error) *error = "node not found for testTag: " + tag;
        return ARTLET_ERR_NOT_FOUND;
    }
    return tap(cx, cy, out_input_seq, error);
}

artlet_status_t FakeBackend::touch(runtime::TouchAction action,
                                     int32_t x,
                                     int32_t y,
                                     uint64_t* out_input_seq,
                                     std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    ++input_seq_;
    bool trigger_tap = false;
    switch (action) {
        case runtime::TouchAction::Down:
            touch_active_ = true;
            touch_down_x_ = x;
            touch_down_y_ = y;
            break;
        case runtime::TouchAction::Move:
            break;
        case runtime::TouchAction::Up:
            if (touch_active_) {
                int32_t dx = x - touch_down_x_;
                int32_t dy = y - touch_down_y_;
                if (dx * dx + dy * dy <= 24 * 24) {
                    trigger_tap = true;
                }
                touch_active_ = false;
            }
            break;
        case runtime::TouchAction::Cancel:
            touch_active_ = false;
            break;
    }
    if (trigger_tap) {
        for (const auto& n : build_nodes_locked()) {
            if (x >= n.left && x < n.right && y >= n.top && y < n.bottom) {
                if (n.test_tag == "increment") {
                    ++counter_;
                    ++tree_version_;
                    render_locked();
                } else if (n.test_tag == "reset") {
                    counter_ = 0;
                    ++tree_version_;
                    render_locked();
                }
                break;
            }
        }
    }
    if (out_input_seq) *out_input_seq = input_seq_;
    return ARTLET_OK;
}

artlet_status_t FakeBackend::swipe(int32_t /*x1*/,
                                     int32_t /*y1*/,
                                     int32_t /*x2*/,
                                     int32_t /*y2*/,
                                     int32_t /*duration_ms*/,
                                     uint64_t* out_input_seq,
                                     std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    ++input_seq_;
    if (out_input_seq) *out_input_seq = input_seq_;
    return ARTLET_OK;
}

artlet_status_t FakeBackend::long_press(int32_t x,
                                          int32_t y,
                                          int32_t /*duration_ms*/,
                                          uint64_t* out_input_seq,
                                          std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    ++input_seq_;
    for (const auto& n : build_nodes_locked()) {
        if (x >= n.left && x < n.right && y >= n.top && y < n.bottom) {
            if (n.test_tag == "increment") {
                counter_ += 10;
                ++tree_version_;
                render_locked();
            } else if (n.test_tag == "reset") {
                counter_ = 0;
                ++tree_version_;
                render_locked();
            }
            break;
        }
    }
    if (out_input_seq) *out_input_seq = input_seq_;
    return ARTLET_OK;
}

artlet_status_t FakeBackend::long_press_tag(const std::string& tag,
                                              int32_t duration_ms,
                                              uint64_t* out_input_seq,
                                              std::string* error) {
    int32_t cx = -1, cy = -1;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) {
            if (error) *error = "backend is not running";
            return ARTLET_ERR_EXECUTION;
        }
        for (const auto& n : build_nodes_locked()) {
            if (n.test_tag == tag) {
                cx = (n.left + n.right) / 2;
                cy = (n.top + n.bottom) / 2;
                break;
            }
        }
    }
    if (cx < 0) {
        if (error) *error = "node not found for testTag: " + tag;
        return ARTLET_ERR_NOT_FOUND;
    }
    return long_press(cx, cy, duration_ms, out_input_seq, error);
}

artlet_status_t FakeBackend::scroll(const std::string& tag,
                                      const std::string& direction,
                                      int32_t /*distance_px*/,
                                      int32_t /*duration_ms*/,
                                      uint64_t* out_input_seq,
                                      std::string* error) {
    if (direction != "down" && direction != "up" && direction != "left" && direction != "right") {
        if (error) *error = "invalid scroll direction: " + direction + " (expected down|up|left|right)";
        return ARTLET_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    if (!tag.empty()) {
        bool found = false;
        for (const auto& n : build_nodes_locked()) {
            if (n.test_tag == tag) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (error) *error = "node not found for testTag: " + tag;
            return ARTLET_ERR_NOT_FOUND;
        }
    }
    ++input_seq_;
    if (out_input_seq) *out_input_seq = input_seq_;
    return ARTLET_OK;
}

artlet_status_t FakeBackend::key(int32_t /*keycode*/, uint64_t* out_input_seq, std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    ++input_seq_;
    if (out_input_seq) *out_input_seq = input_seq_;
    return ARTLET_OK;
}

artlet_status_t FakeBackend::text(const std::string& /*text*/, uint64_t* out_input_seq, std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    ++input_seq_;
    if (out_input_seq) *out_input_seq = input_seq_;
    return ARTLET_OK;
}

artlet_status_t FakeBackend::advance_clock(int64_t delta_ms, std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    if (delta_ms > 0) {
        clock_.advance_ns(delta_ms * 1'000'000LL);
    }
    return ARTLET_OK;
}

artlet_status_t FakeBackend::configure_network(int32_t online_mode,
                                                 int32_t latency_ms,
                                                 runtime::NetworkState* out_state,
                                                 std::string* error) {
    if (online_mode < -1 || online_mode > 1) {
        if (error) *error = "invalid online_mode";
        return ARTLET_ERR_INVALID_ARG;
    }
    if (latency_ms < -1 || latency_ms > 30000) {
        if (error) *error = "invalid latency_ms";
        return ARTLET_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    if (online_mode == 0) network_online_ = false;
    if (online_mode == 1) network_online_ = true;
    if (latency_ms >= 0) network_latency_ms_ = latency_ms;
    if (out_state) {
        out_state->online = network_online_;
        out_state->latency_ms = network_latency_ms_;
        out_state->transport = network_online_ ? "wifi" : "none";
    }
    return ARTLET_OK;
}

artlet_status_t FakeBackend::dump_tree(bool /*unmerged*/,
                                         std::vector<runtime::UiNode>* out_nodes,
                                         std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    if (out_nodes) *out_nodes = build_nodes_locked();
    return ARTLET_OK;
}

artlet_status_t FakeBackend::wait_idle(artlet_idle_mode_t /*mode*/,
                                         uint64_t /*after_input*/,
                                         uint32_t /*timeout_ms*/,
                                         artlet_idle_report_t* out_report,
                                         std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_) {
        if (error) *error = "backend is not running";
        return ARTLET_ERR_EXECUTION;
    }
    if (out_report) {
        out_report->is_idle = 1u;
        out_report->last_committed_frame = frame_id_;
        out_report->last_input_sequence = input_seq_;
        out_report->reason = "idle";
    }
    return ARTLET_OK;
}

artlet_status_t FakeBackend::snapshot(runtime::SnapshotResult* out_snapshot,
                                        std::string* error,
                                        bool include_pixels, bool /*unmerged*/) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_ || !fb_.valid()) {
        if (error) *error = "backend not initialized";
        return ARTLET_ERR_EXECUTION;
    }
    if (include_pixels) {
        out_snapshot->shm_owner = pal::SharedMemory::create_immutable_copy(
            "artlet-test-snap", fb_.pixels(), fb_.byte_size(), error);
        if (!out_snapshot->shm_owner.valid()) {
            return ARTLET_ERR_EXECUTION;
        }
        out_snapshot->shm_fd = out_snapshot->shm_owner.fd();
    } else {
        out_snapshot->shm_owner.reset();
        out_snapshot->shm_fd = -1;
    }
    out_snapshot->meta.frame_id = frame_id_;
    out_snapshot->meta.tree_version = tree_version_;
    out_snapshot->meta.input_sequence = input_seq_;
    out_snapshot->meta.timestamp_ns = clock_.monotonic_ns();
    out_snapshot->meta.buffer = fb_.descriptor();
    out_snapshot->nodes = build_nodes_locked();
    return ARTLET_OK;
}

bool FakeBackend::copy_frame_if_newer(uint64_t last_frame_id,
                                      uint64_t* out_frame_id,
                                      uint32_t* out_width,
                                      uint32_t* out_height,
                                      uint32_t* out_stride,
                                      std::vector<uint8_t>* out_rgba,
                                      gfx::SharedFrame* out_shared) const {
    if (out_shared) *out_shared = {};
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_ || !fb_.valid() || frame_id_ == last_frame_id) {
        return false;
    }
    if (out_frame_id) *out_frame_id = frame_id_;
    if (out_width) *out_width = fb_.width();
    if (out_height) *out_height = fb_.height();
    if (out_stride) *out_stride = fb_.stride();
    if (out_rgba) {
        const size_t bytes = fb_.byte_size();
        out_rgba->resize(bytes);
        std::memcpy(out_rgba->data(), fb_.pixels(), bytes);
    }
    return true;
}

json::Value FakeBackend::status_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    json::Value::Object obj;
    obj["backend"] = name();
    obj["running"] = running_;
    obj["logicalUid"] = logical_uid_;
    obj["targetPath"] = target_path_;
    obj["frameId"] = frame_id_;
    obj["treeVersion"] = tree_version_;
    obj["inputSequence"] = input_seq_;
    obj["uptimeMs"] = clock_.uptime_ms();
    obj["width"] = fb_.width();
    obj["height"] = fb_.height();
    {
        json::Value::Object net;
        net["online"] = network_online_;
        net["latencyMs"] = static_cast<int64_t>(network_latency_ms_);
        net["transport"] = network_online_ ? "wifi" : "none";
        obj["network"] = json::Value(std::move(net));
    }
    return json::Value(std::move(obj));
}

}  // namespace artlet::tests
