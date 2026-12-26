#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "graphics/gfx_export.hpp"
#include "graphics/graphics_policy.hpp"
#include "graphics/surface_transaction.hpp"

namespace artlet::gfx {

using HwuiFrameCallbackFn = void (*)(const uint8_t* rgba_pixels,
                                     int32_t width,
                                     int32_t height,
                                     int32_t stride_bytes,
                                     uint64_t frame_number,
                                     void* userdata);

struct HwuiSurfaceOps {
    int32_t (*create_host_surface)(void* jni_env,
                                   int32_t width,
                                   int32_t height,
                                   HwuiFrameCallbackFn callback,
                                   void* userdata,
                                   void** out_java_surface,
                                   uint64_t* out_surface_id) = nullptr;
    int32_t (*resize_host_surface)(uint64_t surface_id, int32_t width, int32_t height) = nullptr;
    void (*destroy_host_surface)(uint64_t surface_id) = nullptr;
    void* (*get_host_surface_window)(uint64_t surface_id) = nullptr;
    uint64_t (*find_surface_id_by_window)(const void* native_window) = nullptr;
    int32_t (*publish_host_surface_rgba)(uint64_t surface_id,
                                         const uint8_t* rgba_pixels,
                                         int32_t width,
                                         int32_t height,
                                         int32_t stride_bytes) = nullptr;
    void* (*create_java_surface_from_id)(void* jni_env, uint64_t surface_id) = nullptr;
    int64_t (*get_native_surface_ptr_for_id)(uint64_t surface_id,
                                             int64_t existing_native_ptr) = nullptr;
    int32_t (*get_host_surface_size)(uint64_t surface_id,
                                     int32_t* out_width,
                                     int32_t* out_height) = nullptr;
    int32_t (*is_host_surface_valid)(uint64_t surface_id) = nullptr;
};

struct FrameSnapshot {
    int32_t width = 0;
    int32_t height = 0;
    uint64_t frame_number = 0;
    int64_t timestamp_ns = 0;
    std::vector<uint8_t> rgba;  // Tightly packed RGBA8888, top-left origin.
    std::shared_ptr<ahb::Buffer> hardware_buffer;
    bool opaque = false;
};

enum class ChildSurfaceKind {
    SurfaceViewLayer,
    SurfaceTextureProducer,
    ImageReaderConsumer,
};

struct CameraSurfaceDesc {
    uint64_t surface_id = 0;
    uint64_t generation = 0;
    ChildSurfaceKind kind = ChildSurfaceKind::SurfaceViewLayer;
    uint64_t owner_id = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t hal_format = 0x22;  // HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED
    int32_t dataspace = 0;
    uint64_t usage = 0;
    bool alive = false;
};

using ChildSurfaceFrameHook = void (*)(uint64_t surface_id,
                                       uint64_t owner_id,
                                       const std::shared_ptr<const FrameSnapshot>& frame,
                                       void* userdata);

using SceneInvalidationHook = void (*)(uint64_t root_sc_id, uint64_t surface_id, void* userdata);

struct CompositedLayer {
    uint64_t sc_id = 0;
    uint64_t bbq_id = 0;
    uint64_t surface_id = 0;
    std::string name;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    bool has_crop = false;
    int32_t crop_l = 0;
    int32_t crop_t = 0;
    int32_t crop_r = 0;
    int32_t crop_b = 0;
    float alpha = 1.0f;
    float corner_radius = 0.0f;
    int32_t z_order = 0;
    bool opaque = false;
    bool has_bg_color = false;
    uint32_t bg_color_argb = 0xFF000000u;
    std::shared_ptr<const FrameSnapshot> frame;
};

struct TransferStats {
    const char* path = "inactive";
    std::string fallback;
};

struct SurfaceRegistryStats {
    TransferStats vulkan;
    TransferStats gles;
    std::string vulkan_device;
    std::string vulkan_type;
    uint64_t live_surface_controls = 0;
    uint64_t live_transactions = 0;
    uint64_t live_bbqs = 0;
    uint64_t live_child_surfaces = 0;
    uint64_t child_frames_published = 0;
    uint64_t vulkan_shared_frames = 0;
    uint64_t vulkan_readbacks = 0;
    uint64_t gles_shared_frames = 0;
    uint64_t gles_readbacks = 0;
    uint64_t gles_async_frames = 0;
    uint64_t gpu_acquire_waits = 0;
    uint64_t buffer_client_waits = 0;
    uint64_t gpu_buffer_draws = 0;
    uint64_t raster_buffer_draws = 0;
    uint64_t buffer_draw_failures = 0;
    uint64_t buffer_readbacks = 0;
};

// Single process-wide registry (in libartlet_gfx.so) connecting AOSP SurfaceControl,
// BLASTBufferQueue, ArtletHostSurface (ANativeWindow), App EGL/GLES swap buffers,
// SurfaceTexture producers, and HostViewRoot compositing.
class ARTLET_GFX_API HostSurfaceRegistry {
public:
    static HostSurfaceRegistry& instance();

    void set_hwui_ops(const HwuiSurfaceOps& ops);
    void configure_buffer_layers(bool gpu, bool pack_support);
    const char* layer_fallback(uint64_t surface_id, BufferProducer producer) const;
    void record_vulkan_device(const char* name, const char* type);
    bool publish_buffer(uint64_t surface_id, std::shared_ptr<ahb::Buffer> buffer,
                        bool opaque, BufferProducer producer, int64_t timestamp_ns = 0);
    void record_vulkan_readback(bool staged_buffer, const char* reason);
    void record_gles_readback(const char* reason);
    bool acquire_buffer(const ahb::Buffer* buffer, bool gpu);
    const uint8_t* read_buffer_pixels(const ahb::Buffer* buffer);
    void record_buffer_draw(uint64_t surface_id, int32_t result);
    void clear_hwui_ops();
    bool has_hwui_ops() const;

    void set_scene_invalidation_hook(SceneInvalidationHook hook, void* userdata,
                                     SceneInvalidationHook vulkan_hook = nullptr);
    void notify_scene_invalidated(uint64_t root_sc_id, uint64_t surface_id);

    // ---- Low-level Child Surface (backed by real ArtletHostSurface / ANativeWindow) ----
    uint64_t create_child_surface(int32_t width,
                                  int32_t height,
                                  ChildSurfaceKind kind,
                                  uint64_t owner_id,
                                  ChildSurfaceFrameHook hook,
                                  void* hook_userdata);
    bool resize_child_surface(uint64_t surface_id, int32_t width, int32_t height);
    void destroy_child_surface(uint64_t surface_id);

    void* get_window_for_surface(uint64_t surface_id) const;
    uint64_t find_surface_id_by_window(const void* native_window) const;
    // Only one EGL surface or live Vulkan swapchain may produce for a window.
    // Replacement is atomic so a retired swapchain cannot detach its successor.
    bool replace_producer(uint64_t id, const void* expected, const void* next);
    // BufferQueue consumer size, independent of the producer's requested buffers.
    bool get_consumer_size(const void* native_window, int32_t* out_w, int32_t* out_h) const;
    // NATIVE_WINDOW_DEFAULT_WIDTH/HEIGHT include a user override until reset to 0x0.
    void set_user_dimensions(uint64_t surface_id, int32_t width, int32_t height);
    bool get_default_buffer_size(uint64_t surface_id, int32_t& width, int32_t& height) const;
    bool get_surface_size(uint64_t surface_id, int32_t* out_w, int32_t* out_h) const;
    bool is_surface_valid(uint64_t surface_id) const;
    void* create_java_surface(void* jni_env, uint64_t surface_id) const;
    int64_t get_native_surface_ptr(uint64_t surface_id, int64_t existing_native_ptr) const;

    void set_child_surface_format(uint64_t surface_id,
                                  int32_t hal_format,
                                  int32_t dataspace,
                                  uint64_t usage);
    bool describe_camera_surface(uint64_t surface_id, CameraSurfaceDesc* out) const;
    void record_native_surface_ptr(int64_t native_ptr, uint64_t surface_id);
    bool find_surface_by_native_ptr(int64_t native_ptr,
                                    uint64_t* out_surface_id,
                                    uint64_t* out_generation) const;

    // Publishes RGBA pixels (top-left origin) through ArtletHostSurface callback & mailbox.
    bool publish_rgba(uint64_t surface_id,
                      const uint8_t* rgba_pixels,
                      int32_t width,
                      int32_t height,
                      int32_t stride_bytes,
                      int64_t timestamp_ns = 0);

    std::shared_ptr<const FrameSnapshot> latest_frame(uint64_t surface_id) const;

    // ---- Logical SurfaceControl Graph ----
    uint64_t create_surface_control(const std::string& name,
                                    uint64_t parent_id,
                                    int32_t width,
                                    int32_t height,
                                    uint32_t flags);
    uint64_t copy_surface_control(uint64_t sc_id);
    struct InputTarget {
        float x, y, sx, sy;
        int32_t z;
        uint64_t order;
    };
    bool input_target(uint64_t root, uint64_t sc, float x, float y, bool hit, InputTarget*) const;
    uint64_t create_from_window(void* window, const char* name);
    void update_default_buffer_size(uint64_t sc_id, int32_t width, int32_t height);
    void disconnect_surface_control(uint64_t sc_id);
    void release_surface_control(uint64_t sc_id);

    // ---- SurfaceControl.Transaction ----
    uint64_t create_transaction();
    void destroy_transaction(uint64_t tx_id);
    void clear_transaction(uint64_t tx_id);
    void merge_transaction(uint64_t dst_tx_id, uint64_t src_tx_id);
    void apply_transaction(uint64_t tx_id);
    void tx_buffer(uint64_t tx, uint64_t sc, ahb::Buffer* buffer, int fence);
    void tx_unset_buffer(uint64_t tx, uint64_t sc);
    void tx_edit(uint64_t tx, uint64_t sc, std::function<void(SurfaceLayer&)> edit);
    void tx_listener(uint64_t tx, TransactionListener listener);
    void tx_timing(uint64_t tx, int64_t value, bool timeline);
    uint64_t begin_frame();
    void frame_committed(uint64_t serial);

    void tx_set_layer(uint64_t tx_id, uint64_t sc_id, int32_t z);
    void tx_set_relative_layer(uint64_t tx_id, uint64_t sc_id, uint64_t rel_sc_id, int32_t z);
    void tx_set_position(uint64_t tx_id, uint64_t sc_id, float x, float y);
    void tx_set_matrix(uint64_t tx_id,
                       uint64_t sc_id,
                       float dsdx,
                       float dtdx,
                       float dtdy,
                       float dsdy);
    void tx_set_crop(uint64_t tx_id,
                     uint64_t sc_id,
                     int32_t l,
                     int32_t t,
                     int32_t r,
                     int32_t b);
    void tx_set_alpha(uint64_t tx_id, uint64_t sc_id, float alpha);
    void tx_set_flags(uint64_t tx_id, uint64_t sc_id, uint32_t flags, uint32_t mask);
    void tx_reparent(uint64_t tx_id, uint64_t sc_id, uint64_t new_parent_id);
    void tx_remove(uint64_t tx_id, uint64_t sc_id);
    void tx_set_buffer_size(uint64_t tx_id, uint64_t sc_id, int32_t w, int32_t h);
    void tx_set_destination_frame(uint64_t tx_id, uint64_t sc_id, int32_t w, int32_t h);
    void tx_set_color(uint64_t tx_id, uint64_t sc_id, float r, float g, float b);
    void tx_set_corner_radius(uint64_t tx_id, uint64_t sc_id, float radius);

    // ---- BLASTBufferQueue ----
    uint64_t create_bbq(const std::string& name, bool update_destination_frame);
    void update_bbq(uint64_t bbq_id, uint64_t sc_id, int32_t width, int32_t height, int32_t format);
    bool is_same_surface_control(uint64_t bbq_id, uint64_t sc_id) const;
    uint64_t get_bbq_surface_id(uint64_t bbq_id) const;
    uint64_t get_bbq_last_frame_num(uint64_t bbq_id) const;
    void destroy_bbq(uint64_t bbq_id);

    // ---- HostViewRoot Compositing Query ----
    // Collects all visible child SurfaceView/BLAST layers under `root_sc_id` (or all active
    // layers if `root_sc_id == 0`), sorted by z_order ascending.
    std::vector<CompositedLayer> snapshot_composited_layers(uint64_t root_sc_id) const;

    SurfaceRegistryStats stats() const;
    void reset_for_teardown();

private:
    HostSurfaceRegistry() = default;

    struct ChildSurfaceEntry;
    struct SurfaceControlNode;
    struct TxOp;
    struct TransactionState;
    struct Submission;
    void drain_submissions();
    void latch(Submission& submission);
    void enqueue_locked(TransactionState& state, TxOp op);
    void release_references_locked(const TransactionState& state);
    struct BlastQueueEntry;

    static void on_host_surface_frame_trampoline(const uint8_t* rgba_pixels,
                                                 int32_t width,
                                                 int32_t height,
                                                 int32_t stride_bytes,
                                                 uint64_t frame_number,
                                                 void* userdata);

    void on_child_surface_frame(uint64_t surface_id,
                                const uint8_t* rgba_pixels,
                                int32_t width,
                                int32_t height,
                                int32_t stride_bytes,
                                uint64_t frame_number,
                                int64_t timestamp_ns);

    uint64_t find_root_sc_locked(uint64_t sc_id) const;
    bool publish_snapshot(uint64_t surface_id, std::shared_ptr<FrameSnapshot> snap,
                          BufferProducer producer);

    mutable std::mutex mu_;
    std::unordered_map<uint64_t, const void*> producers_;
    HwuiSurfaceOps hwui_ops_{};
    SceneInvalidationHook scene_hook_ = nullptr;
    SceneInvalidationHook vulkan_hook_ = nullptr;
    void* scene_hook_userdata_ = nullptr;

    uint64_t next_sc_id_ = 100;
    uint64_t next_tx_id_ = 100;
    uint64_t next_bbq_id_ = 100;
    uint64_t next_order_ = 1;
    uint64_t next_surface_generation_ = 1;
    uint64_t child_frames_published_ = 0;
    const char* vulkan_fallback_ = "unconfigured";
    const char* gles_fallback_ = "unconfigured";
    SurfaceRegistryStats buffer_stats_{};

    std::unordered_map<uint64_t, std::shared_ptr<ChildSurfaceEntry>> child_surfaces_;
    mutable std::unordered_map<int64_t, uint64_t> native_ptr_to_surface_id_;
    std::unordered_map<uint64_t, std::shared_ptr<SurfaceControlNode>> surface_controls_;
    std::unordered_map<uint64_t, std::unique_ptr<TransactionState>> transactions_;
    std::deque<std::unique_ptr<Submission>> submitted_;
    std::deque<std::unique_ptr<Submission>> completing_;
    bool draining_ = false;
    uint64_t latched_ = 0;
    uint64_t presented_ = 0;
    std::unordered_map<uint64_t, std::shared_ptr<BlastQueueEntry>> bbqs_;
};

}  // namespace artlet::gfx
