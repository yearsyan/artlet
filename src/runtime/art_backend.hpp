#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <set>
#include <optional>
#include <shared_mutex>
#include <string>
#include <pthread.h>
#include <thread>
#include <vector>

#include "graphics/framebuffer.hpp"
#include "platform/pal.hpp"
#include "runtime/backend.hpp"
#include "runtime/hwui_bridge.hpp"
#include "runtime/runtime_pack.hpp"

namespace artlet::runtime {

// Host ART runtime backend.
// Dynamically loads libart.so and libandroid_runtime.so from an Artlet Runtime Pack via
// JNI_CreateJavaVM, keeping the main repository decoupled from AOSP internal C++ headers.
//
// Boots ArtletBootstrap on a dedicated Android main Looper thread for live APK execution
// and bridges input/tree/frame commits to ControlServer.
class ArtRuntimeBackend final : public IRuntimeBackend {
public:
    explicit ArtRuntimeBackend(const std::filesystem::path& packages_dir = {})
        : packages_dir_(packages_dir) {}
    ~ArtRuntimeBackend() override;

    std::string name() const override { return "art"; }
    artlet_status_t start(const artlet_runtime_config_t& config, std::string* error) override;
    // Run independent host setup on the caller while the APK boots on the VM thread.
    artlet_status_t start_with_task(const artlet_runtime_config_t& config, std::string* error,
                                    const std::function<void()>& task);
    void stop() override;
    void set_standalone_process(bool standalone) { standalone_process_ = standalone; }
    bool is_standalone_process() const { return standalone_process_; }
    bool is_running() const { return running_.load(std::memory_order_acquire); }
    bool cli_stopping() const { return cli_stopping_.load(); }
    void set_compat_mode(const std::string& mode) { compat_mode_ = mode; }
    void set_webview(const std::string& engine, const std::filesystem::path& plugins) {
        webview_engine_ = engine;
        webview_plugins_ = plugins;
    }
    void set_renderer_mode(RendererMode mode) { renderer_mode_ = mode; }
    RendererMode renderer_mode() const { return renderer_mode_; }
    void set_freeform_mode(bool freeform) { freeform_mode_ = freeform; }
    bool is_freeform_mode() const { return freeform_mode_; }
    const HwuiBridge& hwui_bridge() const { return hwui_bridge_; }
    bool is_gpu_renderer_selected() const { return graphics_telemetry_.selected == "gpu"; }
    bool stop_for_cli(std::chrono::milliseconds vm_destroy_grace,
                      std::chrono::milliseconds total_deadline,
                      bool* out_app_teardown_done,
                      std::string* out_diag);

    artlet_status_t tap(int32_t x, int32_t y, uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t tap_tag(const std::string& tag, uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t touch(TouchAction action,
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
    artlet_status_t clear_text(uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t ime_action(int32_t action_id, uint64_t* out_input_seq, std::string* error) override;
    artlet_status_t touch_interactive(TouchAction action,
                                      int32_t x,
                                      int32_t y,
                                      int64_t received_ns,
                                      uint64_t* out_input_seq,
                                      std::string* error) override;
    artlet_status_t swipe_interactive(int32_t x1,
                                      int32_t y1,
                                      int32_t x2,
                                      int32_t y2,
                                      int32_t duration_ms,
                                      int64_t received_ns,
                                      uint64_t* out_input_seq,
                                      std::string* error) override;
    artlet_status_t key_interactive(int32_t keycode,
                                    int64_t received_ns,
                                    uint64_t* out_input_seq,
                                    std::string* error) override;
    artlet_status_t text_interactive(const std::string& text_value,
                                     int64_t received_ns,
                                     uint64_t* out_input_seq,
                                     std::string* error) override;
    artlet_status_t hover_interactive(HoverAction action,
                                      int32_t x,
                                      int32_t y,
                                      int32_t button_state,
                                      int32_t meta_state,
                                      std::string* error) override;
    artlet_status_t scroll_interactive(int32_t x,
                                       int32_t y,
                                       float h_scroll,
                                       float v_scroll,
                                       int32_t meta_state,
                                       int64_t received_ns,
                                       uint64_t* out_input_seq,
                                       std::string* error) override;
    artlet_status_t mouse_button_interactive(MouseButtonAction action,
                                             int32_t android_button,
                                             int32_t x,
                                             int32_t y,
                                             int32_t button_state,
                                             int32_t meta_state,
                                             int64_t received_ns,
                                             uint64_t* out_input_seq,
                                             std::string* error) override;
    artlet_status_t multi_touch_interactive(TouchAction action,
                                            int32_t x0,
                                            int32_t y0,
                                            int32_t x1,
                                            int32_t y1,
                                            int32_t meta_state,
                                            int64_t received_ns,
                                            uint64_t* out_input_seq,
                                            std::string* error) override;
    artlet_status_t pinch_interactive(int32_t cx,
                                      int32_t cy,
                                      float scale_delta,
                                      int32_t meta_state,
                                      int64_t received_ns,
                                      uint64_t* out_input_seq,
                                      std::string* error) override;
    artlet_status_t key_event_interactive(KeyAction action,
                                          int32_t keycode,
                                          int32_t meta_state,
                                          int32_t repeat_count,
                                          int64_t received_ns,
                                          uint64_t* out_input_seq,
                                          std::string* error) override;
    artlet_status_t text_composition_interactive(const std::string& text_value,
                                                 int32_t cursor_start,
                                                 int32_t selection_len,
                                                 int64_t received_ns,
                                                 uint64_t* out_input_seq,
                                                 std::string* error) override;
    void sync_host_clipboard(const std::string& text_value) override;
    artlet_status_t resize_display(uint32_t width,
                                   uint32_t height,
                                   uint32_t dpi,
                                   bool interactive,
                                   DisplayResizeResult* out_result,
                                   std::string* error) override;
    bool handles_resize_in_place() const override;
    artlet_status_t advance_clock(int64_t delta_ms, std::string* error) override;
    artlet_status_t configure_network(int32_t online_mode,
                                        int32_t latency_ms,
                                        NetworkState* out_state,
                                        std::string* error) override;
    artlet_status_t reload_device_config(std::string* out_summary, std::string* error) override;
    artlet_status_t start_activity(const std::string& action,
                                   const std::string& data_uri,
                                   const std::string& component,
                                   std::string* out_detail,
                                   std::string* error) override;
    uint32_t logical_uid() const { return logical_uid_; }
    artlet_status_t dump_tree(bool unmerged,
                                std::vector<UiNode>* out_nodes,
                                std::string* error) override;
    artlet_status_t wait_idle(artlet_idle_mode_t mode,
                                uint64_t after_input,
                                uint32_t timeout_ms,
                                artlet_idle_report_t* out_report,
                                std::string* error) override;
    artlet_status_t snapshot(SnapshotResult* out_snapshot,
                               std::string* error,
                               bool include_pixels = true, bool unmerged = false) override;
    artlet_status_t snapshot_with_timeout(SnapshotResult* out_snapshot,
                                            std::string* error,
                                            bool include_pixels,
                                            bool unmerged,
                                            uint32_t timeout_ms) override;
    bool copy_frame_if_newer(uint64_t last_frame_id,
                             uint64_t* out_frame_id,
                             uint32_t* out_width,
                             uint32_t* out_height,
                             uint32_t* out_stride,
                             std::vector<uint8_t>* out_rgba,
                             gfx::SharedFrame* out_shared = nullptr) const override;
    void set_frame_commit_listener(FrameCommitListener listener) override;
    void set_pointer_icon_listener(PointerIconListener listener) override;
    void set_ime_focus_rect_listener(ImeFocusRectListener listener) override;
    void set_clipboard_listener(ClipboardListener listener) override;
    void set_display_resize_listener(DisplayResizeListener listener) override;
    void set_app_icon_listener(AppIconListener listener) override;
    void notify_display_refresh_rate(float refresh_hz) override;
    void set_display_paused(bool paused) override;
    void trim_memory(int32_t level);
    bool is_controlled_clock() const override;
    bool has_uncaught_error() const override;
    std::string window_title() const override;
    bool copy_window_icon(uint32_t* out_width,
                          uint32_t* out_height,
                          std::vector<uint8_t>* out_rgba) const override;
    void set_wants_app_icon(bool enabled);
    bool wants_app_icon() const { return wants_app_icon_.load(std::memory_order_acquire); }
    json::Value status_json() const override;
    bool debug_snapshot(RuntimeDebugSnapshot* out) const override;
    bool compatibility_report(json::Value* out, std::string* error) override;
    std::vector<std::string> system_services() override;
    json::Value frame_stats_json(bool reset, bool include_samples) override;

    // Internal JNI callbacks invoked by dev.artlet.bootstrap.NativeBridge.
    void on_java_ready(const std::string& package_name,
                       const std::string& activity_name,
                       const std::string& app_label = {});
    void on_java_set_app_icon(uint32_t width, uint32_t height, std::vector<uint8_t> rgba);
    void on_java_error(const std::string& message);
    void on_java_runtime_error(const std::string& source, const std::string& detail);
    void on_java_activity_changed(const std::string& top_activity_name,
                                  const std::string& backstack_json);
    void on_java_teardown_complete(const std::string& remaining_non_daemon_threads);
    gfx::PixelPool& cpu_pixel_pool() { return cpu_pixel_pool_; }
    void record_present(PresentPath path) override {
        present_path_.store(path, std::memory_order_relaxed);
        if (path == PresentPath::Metal) ++metal_presents_;
        if (path == PresentPath::EglImage) ++egl_image_presents_;
        if (path == PresentPath::DmaBuf) ++dmabuf_presents_;
    }
    bool on_java_commit_frame(gfx::SharedFrame frame,
                              uint32_t width,
                              uint32_t height,
                              const std::string& tree_json,
                              uint64_t committed_input_seq);
    bool on_java_commit_rgba_frame(gfx::SharedFrame frame,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t stride_bytes,
                                   const std::string& tree_json,
                                   uint64_t committed_input_seq,
                                   uint64_t root_generation,
                                   uint64_t surface_id,
                                   uint64_t surface_frame_number);
    void on_java_active_renderer_changed(const std::string& active_window_renderer,
                                         uint64_t active_surface_id,
                                         uint64_t active_root_generation);
    void on_java_record_gpu_event(int32_t event_kind);
    void on_java_ack_input_seq(uint64_t input_seq);
    void on_java_ack_input_seqs(const uint64_t* seqs, size_t count);
    void on_java_set_pending_commit_input_seqs(const uint64_t* seqs, size_t count);
    void on_java_set_pointer_icon(int32_t pointer_icon_type);
    void on_java_set_ime_focus_rect(int32_t left, int32_t top, int32_t right, int32_t bottom);
    std::string on_java_get_host_clipboard_text() const;
    void on_java_set_host_clipboard_text(const std::string& text);
    void on_java_display_changed(uint32_t width,
                                 uint32_t height,
                                 uint32_t dpi,
                                 bool freeform,
                                 bool handles_resize_in_place);
    uint64_t last_frame_fingerprint() const;

private:
    class BootstrapCall;
    void run_apk_on_vm_thread(const std::filesystem::path& framework_dex, bool controlled);
    void configure_vm_environment();
    bool init_vm_and_host_runtime(const std::filesystem::path& framework_dex,
                                  void** out_vm,
                                  void** out_env,
                                  std::string* error);

    template <typename... Args>
    artlet_status_t dispatch_input(const char* method, const char* signature, const char* action,
                                    uint64_t* out_input_seq, std::string* error, Args... args);
    template <typename... Args>
    artlet_status_t dispatch_input_tagged(const char* method, const char* signature, const char* action,
                                          bool interactive, int64_t received_ns,
                                          uint64_t* out_input_seq, std::string* error, Args... args);
    void notify_frame_committed(uint64_t frame_id);
    void mark_input_seqs_done_locked(const uint64_t* seqs, size_t count);
    artlet_status_t node_center(const std::string& tag, int32_t* x, int32_t* y, std::string* error);
    void record_inspection_locked(std::vector<UiNode> nodes);
    bool copy_pixels_locked(SnapshotResult* out, std::string* error);

    // Outbound JNI calls share this lock through detach. VM teardown takes it
    // exclusively before deleting the global class reference. Lock before mu_.
    std::shared_mutex jni_mu_;
    std::mutex listener_mu_;
    FrameCommitListener frame_commit_listener_;
    PointerIconListener pointer_icon_listener_;
    ImeFocusRectListener ime_focus_rect_listener_;
    ClipboardListener clipboard_listener_;
    DisplayResizeListener display_resize_listener_;
    AppIconListener app_icon_listener_;
    mutable std::mutex clipboard_mu_;
    std::string host_clipboard_text_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> running_{false};
    std::atomic<bool> wants_app_icon_{false};
    bool standalone_process_ = false;
    std::atomic<bool> cli_stopping_{false};
    bool startup_done_ = false;
    bool art_library_loaded_ = false;
    bool window_preparing_ = false;
    bool startup_ok_ = false;
    bool app_teardown_done_ = false;
    bool gl_shutdown_done_ = false;
    bool vm_thread_exited_ = false;
    std::string startup_error_;
    std::string remaining_non_daemon_threads_;

    uint32_t logical_uid_ = 10000;
    uint32_t display_width_ = kDefaultDisplayWidth;
    uint32_t display_height_ = kDefaultDisplayHeight;
    uint32_t display_dpi_ = kDefaultDisplayDpi;
    bool freeform_mode_ = false;
    bool handles_resize_in_place_ = false;
    std::atomic<bool> handles_resize_in_place_atomic_{false};
    const std::filesystem::path packages_dir_;
    std::string data_dir_;
    std::string target_path_;
    std::string entry_class_;
    std::string package_name_;
    std::string app_label_;
    uint32_t window_icon_width_ = 0;
    uint32_t window_icon_height_ = 0;
    std::vector<uint8_t> window_icon_rgba_;
    std::string activity_name_;
    std::vector<std::string> activity_stack_;

    RuntimePackManifest manifest_;
    std::string compat_mode_ = "trace";
    std::string webview_engine_ = "auto";
    std::filesystem::path webview_plugins_;
    RendererMode renderer_mode_ = RendererMode::Auto;
    GraphicsTelemetry graphics_telemetry_;
    HwuiBridge hwui_bridge_;
    pal::DynamicLibrary libart_;
    pal::DynamicLibrary libhwui_artlet_;
    pal::DynamicLibrary libandroid_runtime_;
    pal::DynamicLibrary libstats_jni_;
    pal::DynamicLibrary librs_jni_;
    pal::DynamicLibrary libaudioeffect_jni_;
    pal::DynamicLibrary libmedia_jni_;
    pal::DynamicLibrary libsoundpool_;
    pal::DynamicLibrary libconnectivity_jni_;
    pal::DynamicLibrary libconnectivity_t_jni_;
    pal::DynamicLibrary libartlet_nb_;
    pal::DynamicLibrary libjavacrypto_;
    pal::RuntimeClock clock_{ARTLET_CLOCK_REALTIME};
    gfx::FrameBuffer fb_;
    gfx::SharedFrame published_pixels_;
    gfx::PixelPool cpu_pixel_pool_;
    uint64_t shared_metal_frames_ = 0;
    uint64_t shared_event_frames_ = 0;
    uint64_t shared_dmabuf_frames_ = 0;
    uint64_t shared_egl_frames_ = 0;
    std::atomic<uint64_t> egl_image_presents_{0};
    std::atomic<uint64_t> metal_presents_{0};
    std::atomic<uint64_t> dmabuf_presents_{0};
    std::atomic<PresentPath> present_path_{PresentPath::Inactive};
    const uint8_t* current_pixels_locked() const;
    // Serialize inspection requests, never ordinary frame publication. The
    // Java main thread publishes the requested pair under mu_ only.
    std::mutex inspection_mu_;
    SnapshotResult inspected_;
    bool inspection_valid_ = false;
    bool inspected_unmerged_ = false;
    bool inspect_pixels_ = false;
    uint64_t inspection_count_ = 0;
    std::string inspection_error_;

    void* java_vm_ = nullptr;
    void* bootstrap_cls_ref_ = nullptr;  // JNI global ref to dev/artlet/bootstrap/ArtletBootstrap
    std::optional<pthread_t> vm_thread_;
    void join_vm_thread();

    uint64_t frame_id_ = 0;
    uint64_t tree_version_ = 0;
    uint64_t input_seq_ = 0;
    uint64_t committed_input_seq_ = 0;
    std::set<uint64_t> completed_input_seqs_;
    std::vector<uint64_t> pending_commit_seqs_;
    mutable std::optional<uint64_t> last_frame_fingerprint_ = 0;
    uint64_t uncaught_error_count_ = 0;
    uint32_t native_bridge_version_ = 0;
    std::string active_window_renderer_ = "none";
    uint64_t active_surface_id_ = 0;
    uint64_t active_root_generation_ = 0;
    uint64_t last_accepted_gpu_frame_ = 0;
    uint64_t published_gpu_frames_ = 0;
    uint64_t sync_dropped_frames_ = 0;
    uint64_t redraw_requests_ = 0;
    uint64_t rejected_stale_frames_ = 0;
    uint64_t commit_failures_ = 0;
    uint64_t recovered_surface_losses_ = 0;
    bool network_online_ = true;
    int32_t network_latency_ms_ = 0;
    std::string last_error_;
    std::string last_idle_reason_ = "idle";
};

}  // namespace artlet::runtime
