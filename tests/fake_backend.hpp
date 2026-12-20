#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "graphics/framebuffer.hpp"
#include "platform/pal.hpp"
#include "runtime/backend.hpp"

namespace artlet::tests {

// Test-only in-memory IRuntimeBackend double used by C++ unit tests (ctest) to verify
// ControlServer Unix Socket RPCs, SCM_RIGHTS memfd immutability/sealing, and PNG export
// without requiring an AOSP Runtime Pack. Not compiled into production binaries.
class FakeBackend final : public runtime::IRuntimeBackend {
public:
    std::string name() const override { return "fake"; }
    artlet_status_t start(const artlet_runtime_config_t& config, std::string* error) override;
    void stop() override;

    artlet_status_t tap(int32_t x, int32_t y, uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t tap_tag(const std::string& tag, uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t touch(runtime::TouchAction action,
                            int32_t x,
                            int32_t y,
                            uint64_t* out_input_seq,
                            std::string* error) override;
    artlet_status_t swipe(int32_t x1,
                            int32_t y1,
                            int32_t x2,
                            int32_t y2,
                            int32_t duration_ms,
                            uint64_t* out_input_seq,
                            std::string* error) override;
    artlet_status_t long_press(int32_t x,
                                 int32_t y,
                                 int32_t duration_ms,
                                 uint64_t* out_input_seq,
                                 std::string* error) override;
    artlet_status_t long_press_tag(const std::string& tag,
                                     int32_t duration_ms,
                                     uint64_t* out_input_seq,
                                     std::string* error) override;
    artlet_status_t scroll(const std::string& tag,
                             const std::string& direction,
                             int32_t distance_px,
                             int32_t duration_ms,
                             uint64_t* out_input_seq,
                             std::string* error) override;
    artlet_status_t key(int32_t keycode, uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t text(const std::string& text, uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t advance_clock(int64_t delta_ms, std::string* error) override;
    artlet_status_t configure_network(int32_t online_mode,
                                        int32_t latency_ms,
                                        runtime::NetworkState* out_state,
                                        std::string* error) override;
    artlet_status_t dump_tree(bool unmerged,
                                std::vector<runtime::UiNode>* out_nodes,
                                std::string* error) override;
    artlet_status_t wait_idle(artlet_idle_mode_t mode,
                                uint64_t after_input,
                                uint32_t timeout_ms,
                                artlet_idle_report_t* out_report,
                                std::string* error) override;
    artlet_status_t snapshot(runtime::SnapshotResult* out_snapshot,
                               std::string* error,
                               bool include_pixels = true, bool unmerged = false) override;
    bool copy_frame_if_newer(uint64_t last_frame_id,
                             uint64_t* out_frame_id,
                             uint32_t* out_width,
                             uint32_t* out_height,
                             uint32_t* out_stride,
                             std::vector<uint8_t>* out_rgba,
                             gfx::SharedFrame* out_shared = nullptr) const override;
    json::Value status_json() const override;

private:
    void render_locked();
    std::vector<runtime::UiNode> build_nodes_locked() const;

    mutable std::mutex mu_;
    bool running_ = false;
    uint32_t logical_uid_ = 10000;
    std::string target_path_;
    pal::RuntimeClock clock_{ARTLET_CLOCK_REALTIME};
    gfx::FrameBuffer fb_;
    int32_t counter_ = 0;
    bool touch_active_ = false;
    bool network_online_ = true;
    int32_t network_latency_ms_ = 0;
    int32_t touch_down_x_ = 0;
    int32_t touch_down_y_ = 0;
    uint64_t frame_id_ = 0;
    uint64_t tree_version_ = 0;
    uint64_t input_seq_ = 0;
};

}  // namespace artlet::tests
