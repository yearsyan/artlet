#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "agent/json.hpp"
#include "artlet/runtime_api.h"
#include "graphics/framebuffer.hpp"
#include "graphics/shared_frame.hpp"

namespace artlet::runtime {

inline constexpr uint32_t kDefaultDisplayWidth = 1080;
inline constexpr uint32_t kDefaultDisplayHeight = 2400;
inline constexpr uint32_t kDefaultDisplayDpi = 420;

struct UiNode {
    std::string node_id;
    std::string test_tag;
    std::string role;
    std::string text;
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
    bool enabled = true;
    std::vector<std::string> actions;
    // Extended accessibility and widget semantics (default-initialized for compatibility).
    std::string parent_id;
    std::string resource_id;
    std::string content_desc;
    std::string hint;
    std::string class_name;
    int32_t window_index = 0;
    bool clickable = false;
    bool long_clickable = false;
    bool scrollable = false;
    bool focusable = false;
    bool focused = false;
    bool editable = false;
    bool checkable = false;
    bool checked = false;
    bool selected = false;
    bool password = false;
    bool window_touchable = true;
    bool window_modal = false;
};

struct TreeJsonOptions {
    bool compact = false;
};

enum class PresentPath { Inactive, Metal, DmaBuf, EglImage, RgbaUpload, PresenterFallback, Resize };

enum class TouchAction : int32_t {
    Down = 0,
    Move = 1,
    Up = 2,
    Cancel = 3,
};

enum class HoverAction : int32_t {
    Enter = 0,
    Move = 1,
    Exit = 2,
};

enum class MouseButtonAction : int32_t {
    Press = 0,
    Release = 1,
};

enum class KeyAction : int32_t {
    Down = 0,
    Up = 1,
};

struct ImeFocusRect {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
};

struct NetworkState {
    bool online = true;
    int32_t latency_ms = 0;
    std::string transport = "wifi";
};

struct DisplayResizeResult {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dpi = 0;
    bool freeform = false;
    bool handles_resize_in_place = false;
    std::string mode;
    uint64_t input_sequence = 0;
};

struct SnapshotResult {
    artlet_frame_metadata_t meta{};
    std::vector<UiNode> nodes;
    std::string activity_name;
    pal::SharedMemory shm_owner;  // Immutable sealed memfd copy owned by this snapshot
    int shm_fd = -1;              // == shm_owner.fd()
};

struct RuntimeDebugSnapshot {
    uint32_t display_width = 0;
    uint32_t display_height = 0;
    uint32_t display_dpi = 0;
    bool freeform_mode = false;
    bool controlled_clock = false;
    bool network_online = true;
    int32_t network_latency_ms = 0;
    std::string package_name;
    std::string activity_name;
    std::string renderer_selected;
    std::string active_window_renderer;
    std::string gl_renderer;
    uint64_t hw_dropped_frames = 0;
    uint64_t sync_dropped_frames = 0;
    uint64_t live_gpu_surfaces = 0;
    uint64_t live_child_surfaces = 0;
    uint64_t live_egl_contexts = 0;
    uint64_t live_surface_textures = 0;
    double readback_ms_p50 = 0.0;
};

class IRuntimeBackend {
public:
    virtual ~IRuntimeBackend() = default;

    virtual std::string name() const = 0;
    virtual artlet_status_t start(const artlet_runtime_config_t& config, std::string* error) = 0;
    virtual void stop() = 0;

    virtual artlet_status_t tap(int32_t x, int32_t y, uint64_t* out_input_seq, std::string* error) = 0;
    virtual artlet_status_t tap_tag(const std::string& tag, uint64_t* out_input_seq, std::string* error) = 0;
    virtual artlet_status_t touch(TouchAction action,
                                    int32_t x,
                                    int32_t y,
                                    uint64_t* out_input_seq,
                                    std::string* error) = 0;
    virtual artlet_status_t swipe(int32_t x1,
                                    int32_t y1,
                                    int32_t x2,
                                    int32_t y2,
                                    int32_t duration_ms,
                                    uint64_t* out_input_seq,
                                    std::string* error) = 0;
    virtual artlet_status_t long_press(int32_t x,
                                         int32_t y,
                                         int32_t duration_ms,
                                         uint64_t* out_input_seq,
                                         std::string* error) = 0;
    virtual artlet_status_t long_press_tag(const std::string& tag,
                                             int32_t duration_ms,
                                             uint64_t* out_input_seq,
                                             std::string* error) = 0;
    virtual artlet_status_t scroll(const std::string& tag,
                                     const std::string& direction,
                                     int32_t distance_px,
                                     int32_t duration_ms,
                                     uint64_t* out_input_seq,
                                     std::string* error) = 0;
    virtual artlet_status_t key(int32_t keycode, uint64_t* out_input_seq, std::string* error) = 0;
    virtual artlet_status_t text(const std::string& text, uint64_t* out_input_seq, std::string* error) = 0;
    virtual artlet_status_t clear_text(uint64_t* out_input_seq, std::string* error) {
        (void)out_input_seq;
        if (error) *error = "clear_text not supported by this backend";
        return ARTLET_ERR_UNSUPPORTED;
    }
    virtual artlet_status_t ime_action(int32_t action_id, uint64_t* out_input_seq, std::string* error) {
        (void)action_id;
        return key(66, out_input_seq, error);
    }
    // Interactive desktop (SDL3) input dispatch: schedules real VSync traversals instead of
    // synchronously pumping synthetic VSync cycles per mouse/key event.
    virtual artlet_status_t touch_interactive(TouchAction action,
                                              int32_t x,
                                              int32_t y,
                                              int64_t received_ns,
                                              uint64_t* out_input_seq,
                                              std::string* error) {
        (void)received_ns;
        return touch(action, x, y, out_input_seq, error);
    }
    virtual artlet_status_t swipe_interactive(int32_t x1,
                                              int32_t y1,
                                              int32_t x2,
                                              int32_t y2,
                                              int32_t duration_ms,
                                              int64_t received_ns,
                                              uint64_t* out_input_seq,
                                              std::string* error) {
        (void)received_ns;
        return swipe(x1, y1, x2, y2, duration_ms, out_input_seq, error);
    }
    virtual artlet_status_t key_interactive(int32_t keycode,
                                            int64_t received_ns,
                                            uint64_t* out_input_seq,
                                            std::string* error) {
        (void)received_ns;
        return key(keycode, out_input_seq, error);
    }
    virtual artlet_status_t text_interactive(const std::string& text_value,
                                             int64_t received_ns,
                                             uint64_t* out_input_seq,
                                             std::string* error) {
        (void)received_ns;
        return text(text_value, out_input_seq, error);
    }
    virtual artlet_status_t hover_interactive(HoverAction action,
                                              int32_t x,
                                              int32_t y,
                                              int32_t button_state,
                                              int32_t meta_state,
                                              std::string* error) {
        (void)action;
        (void)x;
        (void)y;
        (void)button_state;
        (void)meta_state;
        (void)error;
        return ARTLET_OK;
    }
    // Signed framebuffer pixel deltas, positive right/up. The Android bridge
    // converts to MotionEvent axis units using the current ViewConfiguration.
    virtual artlet_status_t scroll_interactive(int32_t x,
                                               int32_t y,
                                               float h_scroll,
                                               float v_scroll,
                                               int32_t meta_state,
                                               int64_t received_ns,
                                               uint64_t* out_input_seq,
                                               std::string* error) {
        (void)x;
        (void)y;
        (void)h_scroll;
        (void)v_scroll;
        (void)meta_state;
        (void)received_ns;
        (void)out_input_seq;
        (void)error;
        return ARTLET_ERR_UNSUPPORTED;
    }
    virtual artlet_status_t mouse_button_interactive(MouseButtonAction action,
                                                     int32_t android_button,
                                                     int32_t x,
                                                     int32_t y,
                                                     int32_t button_state,
                                                     int32_t meta_state,
                                                     int64_t received_ns,
                                                     uint64_t* out_input_seq,
                                                     std::string* error) {
        (void)action;
        (void)android_button;
        (void)x;
        (void)y;
        (void)button_state;
        (void)meta_state;
        (void)received_ns;
        (void)out_input_seq;
        (void)error;
        return ARTLET_ERR_UNSUPPORTED;
    }
    virtual artlet_status_t multi_touch_interactive(TouchAction action,
                                                    int32_t x0,
                                                    int32_t y0,
                                                    int32_t x1,
                                                    int32_t y1,
                                                    int32_t meta_state,
                                                    int64_t received_ns,
                                                    uint64_t* out_input_seq,
                                                    std::string* error) {
        (void)action;
        (void)x0;
        (void)y0;
        (void)x1;
        (void)y1;
        (void)meta_state;
        (void)received_ns;
        (void)out_input_seq;
        (void)error;
        return ARTLET_ERR_UNSUPPORTED;
    }
    virtual artlet_status_t pinch_interactive(int32_t cx,
                                              int32_t cy,
                                              float scale_delta,
                                              int32_t meta_state,
                                              int64_t received_ns,
                                              uint64_t* out_input_seq,
                                              std::string* error) {
        (void)cx;
        (void)cy;
        (void)scale_delta;
        (void)meta_state;
        (void)received_ns;
        (void)out_input_seq;
        (void)error;
        return ARTLET_ERR_UNSUPPORTED;
    }
    virtual artlet_status_t key_event_interactive(KeyAction action,
                                                  int32_t keycode,
                                                  int32_t meta_state,
                                                  int32_t repeat_count,
                                                  int64_t received_ns,
                                                  uint64_t* out_input_seq,
                                                  std::string* error) {
        (void)action;
        (void)meta_state;
        (void)repeat_count;
        return key_interactive(keycode, received_ns, out_input_seq, error);
    }
    virtual artlet_status_t text_composition_interactive(const std::string& text_value,
                                                         int32_t cursor_start,
                                                         int32_t selection_len,
                                                         int64_t received_ns,
                                                         uint64_t* out_input_seq,
                                                         std::string* error) {
        (void)text_value;
        (void)cursor_start;
        (void)selection_len;
        (void)received_ns;
        (void)out_input_seq;
        (void)error;
        return ARTLET_OK;
    }
    virtual void sync_host_clipboard(const std::string& text_value) { (void)text_value; }
    virtual artlet_status_t resize_display(uint32_t width,
                                           uint32_t height,
                                           uint32_t dpi,
                                           bool interactive,
                                           DisplayResizeResult* out_result,
                                           std::string* error) {
        (void)width;
        (void)height;
        (void)dpi;
        (void)interactive;
        (void)out_result;
        (void)error;
        return ARTLET_ERR_UNSUPPORTED;
    }
    virtual bool handles_resize_in_place() const { return false; }
    virtual std::string window_title() const { return {}; }
    virtual bool copy_window_icon(uint32_t* out_width,
                                  uint32_t* out_height,
                                  std::vector<uint8_t>* out_rgba) const {
        (void)out_width;
        (void)out_height;
        (void)out_rgba;
        return false;
    }
    virtual artlet_status_t advance_clock(int64_t delta_ms, std::string* error) = 0;
    // online_mode: -1 unchanged, 0 offline, 1 online; latency_ms: -1 unchanged, >= 0 simulated RTT ms.
    virtual artlet_status_t configure_network(int32_t online_mode,
                                                int32_t latency_ms,
                                                NetworkState* out_state,
                                                std::string* error) = 0;
    virtual artlet_status_t reload_device_config(std::string* out_summary, std::string* /*error*/) {
        if (out_summary) *out_summary = "default";
        return ARTLET_OK;
    }
    virtual artlet_status_t start_activity(const std::string& action,
                                           const std::string& data_uri,
                                           const std::string& component,
                                           std::string* out_detail,
                                           std::string* error) {
        (void)action;
        (void)data_uri;
        (void)component;
        (void)out_detail;
        if (error) *error = "start_activity not supported by this backend";
        return ARTLET_ERR_UNSUPPORTED;
    }
    virtual artlet_status_t dump_tree(bool unmerged,
                                        std::vector<UiNode>* out_nodes,
                                        std::string* error) = 0;
    virtual artlet_status_t wait_idle(artlet_idle_mode_t mode,
                                        uint64_t after_input,
                                        uint32_t timeout_ms,
                                        artlet_idle_report_t* out_report,
                                        std::string* error) = 0;
    virtual artlet_status_t snapshot(SnapshotResult* out_snapshot,
                                       std::string* error,
                                       bool include_pixels = true, bool unmerged = false) = 0;
    virtual artlet_status_t snapshot_with_timeout(SnapshotResult* out_snapshot,
                                                    std::string* error,
                                                    bool include_pixels,
                                                    bool unmerged,
                                                    uint32_t timeout_ms) {
        (void)timeout_ms;
        return snapshot(out_snapshot, error, include_pixels, unmerged);
    }
    // Prefer retaining immutable storage for SDL. A backend without a
    // shareable frame writes out_rgba instead. Returns false if unchanged.
    virtual bool copy_frame_if_newer(uint64_t last_frame_id,
                                     uint64_t* out_frame_id,
                                     uint32_t* out_width,
                                     uint32_t* out_height,
                                     uint32_t* out_stride,
                                     std::vector<uint8_t>* out_rgba,
                                     gfx::SharedFrame* out_shared = nullptr) const = 0;
    virtual void record_present(PresentPath) {}
    using FrameCommitListener = std::function<void(uint64_t frame_id)>;
    virtual void set_frame_commit_listener(FrameCommitListener listener) { (void)listener; }
    using PointerIconListener = std::function<void(int32_t pointer_icon_type)>;
    virtual void set_pointer_icon_listener(PointerIconListener listener) { (void)listener; }
    using ImeFocusRectListener = std::function<void(const ImeFocusRect& rect)>;
    virtual void set_ime_focus_rect_listener(ImeFocusRectListener listener) { (void)listener; }
    using ClipboardListener = std::function<void(const std::string& text)>;
    virtual void set_clipboard_listener(ClipboardListener listener) { (void)listener; }
    using DisplayResizeListener =
        std::function<void(uint32_t width, uint32_t height, uint32_t dpi, bool from_ctl)>;
    virtual void set_display_resize_listener(DisplayResizeListener listener) { (void)listener; }
    using AppIconListener = std::function<void()>;
    virtual void set_app_icon_listener(AppIconListener listener) { (void)listener; }
    virtual void notify_display_refresh_rate(float refresh_hz) { (void)refresh_hz; }
    virtual void set_display_paused(bool paused) { (void)paused; }
    virtual bool is_controlled_clock() const { return false; }
    virtual bool has_uncaught_error() const { return false; }
    virtual json::Value status_json() const = 0;
    virtual bool debug_snapshot(RuntimeDebugSnapshot* out) const {
        (void)out;
        return false;
    }
    virtual std::vector<std::string> system_services() { return {}; }
    virtual bool compatibility_report(json::Value*, std::string* error) {
        if (error) *error = "Compatibility reporting requires an APK runtime";
        return false;
    }
    virtual json::Value frame_stats_json(bool reset, bool include_samples) {
        (void)reset;
        (void)include_samples;
        return json::Value(json::Value::Object{});
    }
};

json::Value node_to_json(const UiNode& node, const TreeJsonOptions& options = {});
json::Value nodes_to_json(const std::vector<UiNode>& nodes);
json::Value nodes_to_json(const std::vector<UiNode>& nodes, const TreeJsonOptions& options);

}  // namespace artlet::runtime
