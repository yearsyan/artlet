#include "platform/startup_trace.hpp"
#include "graphics/host_surface_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace artlet::gfx {

namespace {

constexpr uint32_t kSurfaceCreateHiddenFlag = 0x00000004u;  // SurfaceControl.HIDDEN
constexpr uint32_t kSurfaceCreateOpaqueFlag = 0x00000400u;  // SurfaceControl.OPAQUE
constexpr uint32_t kSurfaceTxHiddenFlag = 0x00000001u;      // SurfaceControl.SURFACE_HIDDEN
constexpr uint32_t kSurfaceTxOpaqueFlag = 0x00000002u;      // SurfaceControl.SURFACE_OPAQUE
constexpr uint32_t kSurfaceFxColorLayerFlag = 0x00020000u;
// Keep buffer-state layer bitmap cache keys disjoint from HWUI window IDs.
constexpr uint64_t kDirectLayer = uint64_t{1} << 60;

// Buffer-state crops live in the local coordinates of each ancestor. Carry
// their intersection up the tree, then convert it to the translated canvas.
struct LayerClip {
    double l, t, r, b;
    void intersect(const LayerClip& area) {
        l = std::max(l, area.l);
        t = std::max(t, area.t);
        r = std::min(r, area.r);
        b = std::min(b, area.b);
    }
    void transform(float sx, float sy, float x, float y) {
        l = l * sx + x;
        t = t * sy + y;
        r = r * sx + x;
        b = b * sy + y;
    }
};

int64_t now_monotonic_ns() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

uint32_t float_rgb_to_argb(float r, float g, float b) {
    auto clamp_u8 = [](float v) -> uint32_t {
        if (v <= 0.0f) return 0u;
        if (v >= 1.0f) return 255u;
        return static_cast<uint32_t>(std::lround(v * 255.0f));
    };
    return 0xFF000000u | (clamp_u8(r) << 16) | (clamp_u8(g) << 8) | clamp_u8(b);
}

}  // namespace

struct HostSurfaceRegistry::ChildSurfaceEntry {
    uint64_t surface_id = 0;
    uint64_t generation = 0;
    ChildSurfaceKind kind = ChildSurfaceKind::SurfaceViewLayer;
    uint64_t owner_id = 0;
    int32_t default_width = 1;
    int32_t default_height = 1;
    int32_t user_width = 0;
    int32_t user_height = 0;
    int32_t hal_format = 0x22;
    int32_t dataspace = 0;
    uint64_t usage = 0x800;
    ChildSurfaceFrameHook hook = nullptr;
    void* hook_userdata = nullptr;
    std::shared_ptr<const FrameSnapshot> latest_frame;
    int64_t pending_timestamp_ns = 0;
    bool buffer_draw_failed = false;
    bool destroyed = false;
};

struct HostSurfaceRegistry::SurfaceControlNode {
    uint64_t id = 0;
    uint64_t creation_order = 0;
    std::string name;
    uint64_t parent_id = 0;
    uint64_t relative_z_parent_id = 0;
    int32_t layer_z = 0;
    bool has_explicit_z = false;
    float pos_x = 0.0f;
    float pos_y = 0.0f;
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    int32_t buffer_w = 0;
    int32_t buffer_h = 0;
    int32_t dest_w = 0;
    int32_t dest_h = 0;
    bool has_crop = false;
    int32_t crop_l = 0;
    int32_t crop_t = 0;
    int32_t crop_r = 0;
    int32_t crop_b = 0;
    float alpha = 1.0f;
    float corner_radius = 0.0f;
    bool hidden = false;
    bool opaque = false;
    bool removed = false;
    bool is_color_layer = false;
    bool has_color = false;
    float color_r = 0.0f;
    float color_g = 0.0f;
    float color_b = 0.0f;
    uint64_t attached_bbq_id = 0;
    uint32_t ref_count = 1;
    SurfaceLayer layer;
    uint64_t last_buffer_serial = 0;
};

struct HostSurfaceRegistry::TxOp {
    enum class Kind {
        SetLayer,
        SetRelativeLayer,
        SetPosition,
        SetMatrix,
        SetCrop,
        SetAlpha,
        SetFlags,
        Reparent,
        Remove,
        SetBufferSize,
        SetDestinationFrame,
        SetColor,
        SetCornerRadius,
        SetBuffer,
        Edit,
    };

    Kind kind = Kind::SetAlpha;
    uint64_t sc_id = 0;
    uint64_t other_sc_id = 0;
    int32_t i0 = 0;
    int32_t i1 = 0;
    int32_t i2 = 0;
    int32_t i3 = 0;
    uint32_t u0 = 0;
    uint32_t u1 = 0;
    float f0 = 0.0f;
    float f1 = 0.0f;
    float f2 = 0.0f;
    float f3 = 0.0f;
    std::shared_ptr<PendingBuffer> buffer;
    std::function<void(SurfaceLayer&)> edit;
};

struct HostSurfaceRegistry::TransactionState {
    std::unordered_set<uint64_t> retained;
    std::vector<TxOp> ops;
    std::vector<TransactionListener> listeners;
    int64_t desired = 0;
    int64_t vsync = -1;
};

struct HostSurfaceRegistry::Submission {
    TransactionState state;
    TransactionStats stats;
    uint64_t serial = 0;
};

struct HostSurfaceRegistry::BlastQueueEntry {
    uint64_t id = 0;
    std::string name;
    bool update_destination_frame = false;
    uint64_t sc_id = 0;
    uint64_t surface_id = 0;
    int32_t width = 1;
    int32_t height = 1;
    int32_t format = 1;
    uint64_t last_frame_num = 0;
    bool destroyed = false;
};

HostSurfaceRegistry& HostSurfaceRegistry::instance() {
    static HostSurfaceRegistry* s = new HostSurfaceRegistry();
    return *s;
}

void HostSurfaceRegistry::set_hwui_ops(const HwuiSurfaceOps& ops) {
    std::lock_guard<std::mutex> lock(mu_);
    hwui_ops_ = ops;
}

void HostSurfaceRegistry::clear_hwui_ops() {
    std::lock_guard<std::mutex> lock(mu_);
    hwui_ops_ = HwuiSurfaceOps{};
}

bool HostSurfaceRegistry::has_hwui_ops() const {
    std::lock_guard<std::mutex> lock(mu_);
    return hwui_ops_.create_host_surface != nullptr;
}

void HostSurfaceRegistry::set_scene_invalidation_hook(SceneInvalidationHook hook, void* userdata,
                                                      SceneInvalidationHook vulkan_hook) {
    std::lock_guard<std::mutex> lock(mu_);
    scene_hook_ = hook;
    vulkan_hook_ = vulkan_hook;
    scene_hook_userdata_ = userdata;
}

void HostSurfaceRegistry::notify_scene_invalidated(uint64_t root_sc_id, uint64_t surface_id) {
    SceneInvalidationHook hook = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        hook = scene_hook_;
        ud = scene_hook_userdata_;
    }
    if (hook) {
        hook(root_sc_id, surface_id, ud);
    }
}

void HostSurfaceRegistry::on_host_surface_frame_trampoline(const uint8_t* rgba_pixels,
                                                           int32_t width,
                                                           int32_t height,
                                                           int32_t stride_bytes,
                                                           uint64_t frame_number,
                                                           void* userdata) {
    const uint64_t surface_id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(userdata));
    if (surface_id == 0) return;
    HostSurfaceRegistry::instance().on_child_surface_frame(
        surface_id, rgba_pixels, width, height, stride_bytes, frame_number, 0);
}

void HostSurfaceRegistry::on_child_surface_frame(uint64_t surface_id,
                                                 const uint8_t* rgba_pixels,
                                                 int32_t width,
                                                 int32_t height,
                                                 int32_t stride_bytes,
                                                 uint64_t frame_number,
                                                 int64_t timestamp_ns) {
    if (!rgba_pixels || width <= 0 || height <= 0 || stride_bytes < width * 4) {
        return;
    }

    auto snap = std::make_shared<FrameSnapshot>();
    snap->width = width;
    snap->height = height;
    snap->frame_number = frame_number;
    snap->timestamp_ns = timestamp_ns;
    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    if (static_cast<size_t>(stride_bytes) == row_bytes) {
        // Allocate and copy once. Keep the published snapshot immutable.
        snap->rgba.assign(rgba_pixels, rgba_pixels + row_bytes * static_cast<size_t>(height));
    } else {
        snap->rgba.resize(row_bytes * static_cast<size_t>(height));
        for (int32_t y = 0; y < height; ++y) {
            std::memcpy(snap->rgba.data() + static_cast<size_t>(y) * row_bytes,
                        rgba_pixels + static_cast<size_t>(y) * static_cast<size_t>(stride_bytes),
                        row_bytes);
        }
    }

    publish_snapshot(surface_id, std::move(snap), BufferProducer::Gles);
}

void HostSurfaceRegistry::configure_buffer_layers(bool gpu, bool pack_support) {
    std::lock_guard lock(mu_);
    const auto& policy = GraphicsPolicy::instance();
    vulkan_fallback_ = policy.layer_fallback(gpu, pack_support, BufferProducer::Vulkan);
    gles_fallback_ = policy.layer_fallback(gpu, pack_support, BufferProducer::Gles);
}

const char* HostSurfaceRegistry::layer_fallback(uint64_t id, BufferProducer producer) const {
    std::lock_guard lock(mu_);
    if (auto reason = producer == BufferProducer::Gles ? gles_fallback_ : vulkan_fallback_)
        return reason;
    auto it = child_surfaces_.find(id);
    if (it == child_surfaces_.end() || !it->second || it->second->destroyed ||
        it->second->kind != ChildSurfaceKind::SurfaceViewLayer || it->second->hook)
        return "surface_not_eligible";
    return it->second->buffer_draw_failed ? "buffer_draw_failed" : nullptr;
}

void HostSurfaceRegistry::record_vulkan_device(const char* name, const char* type) {
    std::lock_guard lock(mu_);
    buffer_stats_.vulkan_device = name;
    buffer_stats_.vulkan_type = type;
}

void HostSurfaceRegistry::record_vulkan_readback(bool staged_buffer, const char* reason) {
    std::lock_guard lock(mu_);
    buffer_stats_.vulkan.path = staged_buffer ? "staging_ahb" : "readback_rgba";
    buffer_stats_.vulkan.fallback = reason;
    ++buffer_stats_.vulkan_readbacks;
}

bool HostSurfaceRegistry::acquire_buffer(const ahb::Buffer* buffer, bool gpu) {
    if (!ahb::has_acquire_wait(buffer)) return true;
    const auto queued = ahb::acquire_image(buffer, gpu);
    std::lock_guard lock(mu_);
    if (queued == ahb::AcquireResult::Queued) ++buffer_stats_.gpu_acquire_waits;
    else ++buffer_stats_.buffer_client_waits;
    return queued != ahb::AcquireResult::Failed;
}

void HostSurfaceRegistry::record_gles_readback(const char* reason) {
    std::lock_guard lock(mu_);
    buffer_stats_.gles.path = "readback_rgba";
    buffer_stats_.gles.fallback = reason;
    ++buffer_stats_.gles_readbacks;
}

const uint8_t* HostSurfaceRegistry::read_buffer_pixels(const ahb::Buffer* buffer) {
    if (ahb::has_gpu_image(buffer)) {
        std::lock_guard lock(mu_);
        ++buffer_stats_.buffer_readbacks;
    }
    return ahb::compositor_pixels(buffer);
}

void HostSurfaceRegistry::record_buffer_draw(uint64_t id, int32_t result) {
    std::lock_guard lock(mu_);
    if (result < 0) {
        ++buffer_stats_.buffer_draw_failures;
        auto it = child_surfaces_.find(id);
        if (it != child_surfaces_.end() && it->second) it->second->buffer_draw_failed = true;
    } else if (result) {
        ++buffer_stats_.gpu_buffer_draws;
    } else {
        ++buffer_stats_.raster_buffer_draws;
    }
}

bool HostSurfaceRegistry::publish_buffer(uint64_t id, std::shared_ptr<ahb::Buffer> buffer,
                                         bool opaque, BufferProducer producer, int64_t timestamp_ns) {
    if (!buffer) return false;
    ahb::Desc desc{};
    ahb::describe(buffer.get(), &desc);
    auto snap = std::make_shared<FrameSnapshot>();
    snap->width = desc.width;
    snap->height = desc.height;
    snap->opaque = opaque;
    snap->timestamp_ns = timestamp_ns;
    snap->hardware_buffer = std::move(buffer);
    return publish_snapshot(id, std::move(snap), producer);
}

bool HostSurfaceRegistry::publish_snapshot(uint64_t surface_id, std::shared_ptr<FrameSnapshot> snap,
                                            BufferProducer producer) {
    ChildSurfaceFrameHook hook = nullptr;
    void* hook_ud = nullptr;
    uint64_t owner_id = 0;
    ChildSurfaceKind kind = ChildSurfaceKind::SurfaceViewLayer;
    uint64_t root_sc_id = 0;
    SceneInvalidationHook scene_hook = nullptr;
    void* scene_ud = nullptr;

    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = child_surfaces_.find(surface_id);
        if (it == child_surfaces_.end() || !it->second || it->second->destroyed) {
            return false;
        }
        auto& entry = *it->second;
        if (snap->hardware_buffer) {
            if (entry.kind != ChildSurfaceKind::SurfaceViewLayer || entry.hook) return false;
            if (ahb::has_gpu_image(snap->hardware_buffer.get())) {
                if (producer == BufferProducer::Gles) {
                    buffer_stats_.gles = {"gpu_shared", ""};
                    ++buffer_stats_.gles_shared_frames;
                    if (ahb::has_acquire_wait(snap->hardware_buffer.get()))
                        ++buffer_stats_.gles_async_frames;
                } else {
                    buffer_stats_.vulkan = {"gpu_shared", ""};
                    ++buffer_stats_.vulkan_shared_frames;
                }
            }
        }
        // Native window callbacks and direct buffer publications share a sequence.
        if (entry.latest_frame && snap->frame_number <= entry.latest_frame->frame_number)
            snap->frame_number = entry.latest_frame->frame_number + 1;
        if (!snap->frame_number) snap->frame_number = 1;
        int64_t ts = snap->timestamp_ns;
        if (ts == 0 && entry.pending_timestamp_ns != 0) {
            ts = entry.pending_timestamp_ns;
            entry.pending_timestamp_ns = 0;
        }
        snap->timestamp_ns = ts != 0 ? ts : now_monotonic_ns();
        entry.latest_frame = snap;
        hook = entry.hook;
        hook_ud = entry.hook_userdata;
        owner_id = entry.owner_id;
        kind = entry.kind;
        ++child_frames_published_;
        if (child_frames_published_ == 1) {
            startup::mark("child_published");
            startup::snapshot("child_published");
        }

        if (kind == ChildSurfaceKind::SurfaceViewLayer && owner_id != 0) {
            auto bit = bbqs_.find(owner_id);
            if (bit != bbqs_.end() && bit->second) {
                bit->second->last_frame_num = snap->frame_number;
                if (bit->second->sc_id != 0) {
                    root_sc_id = find_root_sc_locked(bit->second->sc_id);
                }
            }
            scene_hook = producer == BufferProducer::Vulkan && snap->hardware_buffer && vulkan_hook_
                             ? vulkan_hook_ : scene_hook_;
            scene_ud = scene_hook_userdata_;
        }
    }

    if (hook) {
        hook(surface_id, owner_id, snap, hook_ud);
    }
    if (kind == ChildSurfaceKind::SurfaceViewLayer && scene_hook) {
        scene_hook(root_sc_id, surface_id, scene_ud);
    }
    return true;
}

uint64_t HostSurfaceRegistry::create_child_surface(int32_t width,
                                                   int32_t height,
                                                   ChildSurfaceKind kind,
                                                   uint64_t owner_id,
                                                   ChildSurfaceFrameHook hook,
                                                   void* hook_userdata) {
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
    }
    if (!ops.create_host_surface) {
        return 0;
    }

    const int32_t w = std::max<int32_t>(1, width);
    const int32_t h = std::max<int32_t>(1, height);

    // Note: we pass a small placeholder entry and fill surface_id right after creation.
    // Because ArtletHostSurface does not fire the callback until a frame is queued/published,
    // we pass a dedicated heap token holding the assigned surface_id? Even simpler: allocate
    // a tiny wrapper struct? Wait: ArtletHostSurface::detachAndAbandon() waits for callbacks
    // before returning, so we can pass entry.get() as userdata while holding shared_ptr in map!
    // Wait: let's store surface_id inside ChildSurfaceEntry and pass entry.get() as userdata!
    auto entry = std::make_shared<ChildSurfaceEntry>();
    entry->kind = kind;
    entry->owner_id = owner_id;
    entry->default_width = w;
    entry->default_height = h;
    entry->hal_format = 0x22;  // IMPLEMENTATION_DEFINED
    entry->dataspace = 0;
    entry->usage = (kind == ChildSurfaceKind::SurfaceTextureProducer)
                       ? 0x100u  // AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE
                       : (kind == ChildSurfaceKind::ImageReaderConsumer
                              ? 0x3u     // AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN
                              : 0x800u); // AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY
    entry->hook = hook;
    entry->hook_userdata = hook_userdata;

    auto trampoline = [](const uint8_t* rgba, int32_t fw, int32_t fh, int32_t stride,
                         uint64_t fnum, void* ud) {
        auto* e = static_cast<ChildSurfaceEntry*>(ud);
        if (!e || e->surface_id == 0) return;
        HostSurfaceRegistry::instance().on_child_surface_frame(
            e->surface_id, rgba, fw, fh, stride, fnum, 0);
    };

    uint64_t surf_id = 0;
    if (!ops.create_host_surface(nullptr, w, h, trampoline, entry.get(), nullptr, &surf_id) ||
        surf_id == 0) {
        return 0;
    }
    entry->surface_id = surf_id;
    {
        std::lock_guard<std::mutex> lock(mu_);
        entry->generation = next_surface_generation_++;
        child_surfaces_.emplace(surf_id, std::move(entry));
    }
    static startup::First first_child;
    first_child.mark("child_created");
    return surf_id;
}

bool HostSurfaceRegistry::resize_child_surface(uint64_t surface_id, int32_t width, int32_t height) {
    if (surface_id == 0) return false;
    const int32_t w = std::max<int32_t>(1, width);
    const int32_t h = std::max<int32_t>(1, height);
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
        auto it = child_surfaces_.find(surface_id);
        if (it != child_surfaces_.end() && it->second) {
            it->second->default_width = w;
            it->second->default_height = h;
        }
    }
    return ops.resize_host_surface && ops.resize_host_surface(surface_id, w, h) != 0;
}

void HostSurfaceRegistry::destroy_child_surface(uint64_t surface_id) {
    if (surface_id == 0) return;
    std::shared_ptr<ChildSurfaceEntry> entry;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
        auto it = child_surfaces_.find(surface_id);
        if (it != child_surfaces_.end()) {
            entry = std::move(it->second);
            if (entry) entry->destroyed = true;
            child_surfaces_.erase(it);
        }
        for (auto pit = native_ptr_to_surface_id_.begin();
             pit != native_ptr_to_surface_id_.end();) {
            if (pit->second == surface_id) {
                pit = native_ptr_to_surface_id_.erase(pit);
            } else {
                ++pit;
            }
        }
    }
    // Destroy ArtletHostSurface while `entry` stays alive so detachAndAbandon() waits for
    // any in-flight trampoline callback before `entry` is freed.
    if (ops.destroy_host_surface) {
        ops.destroy_host_surface(surface_id);
    }
}

void* HostSurfaceRegistry::get_window_for_surface(uint64_t surface_id) const {
    if (surface_id == 0) return nullptr;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
    }
    return ops.get_host_surface_window ? ops.get_host_surface_window(surface_id) : nullptr;
}

uint64_t HostSurfaceRegistry::find_surface_id_by_window(const void* native_window) const {
    if (!native_window) return 0;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
    }
    return ops.find_surface_id_by_window ? ops.find_surface_id_by_window(native_window) : 0;
}

bool HostSurfaceRegistry::replace_producer(uint64_t id, const void* expected, const void* next) {
    std::lock_guard lock(mu_);
    auto it = producers_.find(id);
    if ((it == producers_.end() ? nullptr : it->second) != expected) return false;
    if (next) producers_[id] = next;
    else if (it != producers_.end()) producers_.erase(it);
    return true;
}

bool HostSurfaceRegistry::get_consumer_size(const void* native_window,
                                            int32_t* out_w,
                                            int32_t* out_h) const {
    const auto id = find_surface_id_by_window(native_window);
    if (!id) return false;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = child_surfaces_.find(id);
    if (it == child_surfaces_.end() || !it->second) return false;
    if (out_w) *out_w = it->second->default_width;
    if (out_h) *out_h = it->second->default_height;
    return true;
}

void HostSurfaceRegistry::set_user_dimensions(uint64_t surface_id, int32_t width, int32_t height) {
    std::lock_guard lock(mu_);
    auto it = child_surfaces_.find(surface_id);
    if (it == child_surfaces_.end() || !it->second) return;
    it->second->user_width = width;
    it->second->user_height = height;
}

bool HostSurfaceRegistry::get_default_buffer_size(uint64_t surface_id,
                                                  int32_t& width, int32_t& height) const {
    std::lock_guard lock(mu_);
    auto it = child_surfaces_.find(surface_id);
    if (it == child_surfaces_.end() || !it->second) return false;
    const auto& entry = *it->second;
    width = entry.user_width ? entry.user_width : entry.default_width;
    height = entry.user_height ? entry.user_height : entry.default_height;
    return true;
}

bool HostSurfaceRegistry::get_surface_size(uint64_t surface_id,
                                           int32_t* out_w,
                                           int32_t* out_h) const {
    if (surface_id == 0) return false;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
    }
    if (ops.get_host_surface_size && ops.get_host_surface_size(surface_id, out_w, out_h) != 0) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mu_);
    auto it = child_surfaces_.find(surface_id);
    if (it != child_surfaces_.end() && it->second) {
        if (out_w) *out_w = it->second->default_width;
        if (out_h) *out_h = it->second->default_height;
        return true;
    }
    return false;
}

bool HostSurfaceRegistry::is_surface_valid(uint64_t surface_id) const {
    if (surface_id == 0) return false;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
    }
    return ops.is_host_surface_valid && ops.is_host_surface_valid(surface_id) != 0;
}

void* HostSurfaceRegistry::create_java_surface(void* jni_env, uint64_t surface_id) const {
    if (!jni_env || surface_id == 0) return nullptr;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
    }
    return ops.create_java_surface_from_id ? ops.create_java_surface_from_id(jni_env, surface_id)
                                           : nullptr;
}

int64_t HostSurfaceRegistry::get_native_surface_ptr(uint64_t surface_id,
                                                    int64_t existing_native_ptr) const {
    if (surface_id == 0) return 0;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
    }
    const int64_t ptr = ops.get_native_surface_ptr_for_id
                            ? ops.get_native_surface_ptr_for_id(surface_id, existing_native_ptr)
                            : 0;
    if (ptr != 0) {
        std::lock_guard<std::mutex> lock(mu_);
        if (child_surfaces_.find(surface_id) != child_surfaces_.end()) {
            native_ptr_to_surface_id_[ptr] = surface_id;
        }
    }
    return ptr;
}

void HostSurfaceRegistry::set_child_surface_format(uint64_t surface_id,
                                                   int32_t hal_format,
                                                   int32_t dataspace,
                                                   uint64_t usage) {
    if (surface_id == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = child_surfaces_.find(surface_id);
    if (it == child_surfaces_.end() || !it->second || it->second->destroyed) return;
    it->second->hal_format = hal_format;
    it->second->dataspace = dataspace;
    it->second->usage = usage;
}

bool HostSurfaceRegistry::describe_camera_surface(uint64_t surface_id,
                                                  CameraSurfaceDesc* out) const {
    if (surface_id == 0 || !out) return false;
    int32_t host_w = 0;
    int32_t host_h = 0;
    bool has_host_size = false;
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
        auto it = child_surfaces_.find(surface_id);
        if (it == child_surfaces_.end() || !it->second || it->second->destroyed) {
            return false;
        }
        const auto& e = *it->second;
        out->surface_id = e.surface_id;
        out->generation = e.generation;
        out->kind = e.kind;
        out->owner_id = e.owner_id;
        out->width = e.default_width;
        out->height = e.default_height;
        out->hal_format = e.hal_format;
        out->dataspace = e.dataspace;
        out->usage = e.usage;
        out->alive = true;
    }
    if (out->width <= 0 || out->height <= 0) {
        if (ops.get_host_surface_size &&
            ops.get_host_surface_size(surface_id, &host_w, &host_h) != 0 &&
            host_w > 0 && host_h > 0) {
            has_host_size = true;
            out->width = host_w;
            out->height = host_h;
        }
    }
    (void)has_host_size;
    return true;
}

void HostSurfaceRegistry::record_native_surface_ptr(int64_t native_ptr, uint64_t surface_id) {
    if (native_ptr == 0 || surface_id == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = child_surfaces_.find(surface_id);
    if (it != child_surfaces_.end() && it->second && !it->second->destroyed) {
        native_ptr_to_surface_id_[native_ptr] = surface_id;
    }
}

bool HostSurfaceRegistry::find_surface_by_native_ptr(int64_t native_ptr,
                                                     uint64_t* out_surface_id,
                                                     uint64_t* out_generation) const {
    if (native_ptr == 0) return false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto pit = native_ptr_to_surface_id_.find(native_ptr);
        if (pit != native_ptr_to_surface_id_.end()) {
            auto cit = child_surfaces_.find(pit->second);
            if (cit != child_surfaces_.end() && cit->second && !cit->second->destroyed) {
                if (out_surface_id) *out_surface_id = cit->second->surface_id;
                if (out_generation) *out_generation = cit->second->generation;
                return true;
            }
        }
    }
    const uint64_t fallback_sid =
        find_surface_id_by_window(reinterpret_cast<const void*>(static_cast<uintptr_t>(native_ptr)));
    if (fallback_sid == 0) return false;
    std::lock_guard<std::mutex> lock(mu_);
    auto cit = child_surfaces_.find(fallback_sid);
    if (cit == child_surfaces_.end() || !cit->second || cit->second->destroyed) return false;
    native_ptr_to_surface_id_[native_ptr] = fallback_sid;
    if (out_surface_id) *out_surface_id = cit->second->surface_id;
    if (out_generation) *out_generation = cit->second->generation;
    return true;
}

bool HostSurfaceRegistry::publish_rgba(uint64_t surface_id,
                                       const uint8_t* rgba_pixels,
                                       int32_t width,
                                       int32_t height,
                                       int32_t stride_bytes,
                                       int64_t timestamp_ns) {
    if (surface_id == 0 || !rgba_pixels || width <= 0 || height <= 0 || stride_bytes < width * 4) {
        return false;
    }
    HwuiSurfaceOps ops{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        ops = hwui_ops_;
        auto it = child_surfaces_.find(surface_id);
        if (it != child_surfaces_.end() && it->second && timestamp_ns != 0) {
            it->second->pending_timestamp_ns = timestamp_ns;
        }
    }
    if (ops.publish_host_surface_rgba) {
        return ops.publish_host_surface_rgba(surface_id, rgba_pixels, width, height, stride_bytes) !=
               0;
    }
    return false;
}

std::shared_ptr<const FrameSnapshot> HostSurfaceRegistry::latest_frame(uint64_t surface_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (surface_id & kDirectLayer) {
        auto it = surface_controls_.find(surface_id & ~kDirectLayer);
        return it == surface_controls_.end() ? nullptr : it->second->layer.frame;
    }
    auto it = child_surfaces_.find(surface_id);
    if (it == child_surfaces_.end() || !it->second) return nullptr;
    return it->second->latest_frame;
}

// ---- Logical SurfaceControl Graph ----

uint64_t HostSurfaceRegistry::create_surface_control(const std::string& name,
                                                     uint64_t parent_id,
                                                     int32_t width,
                                                     int32_t height,
                                                     uint32_t flags) {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t id = next_sc_id_++;
    auto node = std::make_shared<SurfaceControlNode>();
    node->id = id;
    node->creation_order = next_order_++;
    node->name = name;
    node->parent_id = parent_id;
    node->buffer_w = std::max<int32_t>(0, width);
    node->buffer_h = std::max<int32_t>(0, height);
    node->hidden = (flags & kSurfaceCreateHiddenFlag) != 0;
    node->opaque = (flags & kSurfaceCreateOpaqueFlag) != 0;
    node->is_color_layer = (flags & kSurfaceFxColorLayerFlag) != 0;
    surface_controls_.emplace(id, std::move(node));
    return id;
}

uint64_t HostSurfaceRegistry::create_from_window(void* window, const char* name) {
    uint64_t sid = find_surface_id_by_window(window);
    uint64_t parent = 0;
    {
        std::lock_guard lock(mu_);
        auto it = child_surfaces_.find(sid);
        if (it == child_surfaces_.end() || it->second->kind != ChildSurfaceKind::SurfaceViewLayer)
            return 0;
        auto bbq = bbqs_.find(it->second->owner_id);
        if (bbq == bbqs_.end()) return 0;
        parent = bbq->second->sc_id;
    }
    return parent && name ? create_surface_control(name, parent, 0, 0, 0) : 0;
}

// Resolve even bufferless (input-only) layers. Map the point through every
// ancestor's crop and transform, retaining the inverse for captured drags.
bool HostSurfaceRegistry::input_target(uint64_t root, uint64_t sc, float x, float y,
                                       bool hit, InputTarget* out) const {
    std::lock_guard lock(mu_);
    std::vector<const SurfaceControlNode*> chain;
    while (sc && sc != root && chain.size() < 64) {
        auto it = surface_controls_.find(sc);
        if (it == surface_controls_.end()) return false;
        auto& node = *it->second;
        if (node.removed || node.hidden || node.scale_x <= 0 || node.scale_y <= 0) return false;
        chain.push_back(&node);
        sc = node.parent_id;
    }
    if (!root || sc != root || !surface_controls_.contains(root)) return false;
    *out = {0, 0, 1, 1, 0, 0};
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const auto& n = **it;
        out->x += n.pos_x * out->sx;
        out->y += n.pos_y * out->sy;
        out->sx *= n.scale_x;
        out->sy *= n.scale_y;
        if (n.has_explicit_z) out->z = n.layer_z;
        out->order = n.creation_order;
        x = (x - n.pos_x) / n.scale_x;
        y = (y - n.pos_y) / n.scale_y;
        if (hit && n.has_crop && (x < n.crop_l || x >= n.crop_r || y < n.crop_t || y >= n.crop_b))
            return false;
        int w = n.dest_w ? n.dest_w : n.layer.frame ? n.layer.frame->width : n.buffer_w;
        int h = n.dest_h ? n.dest_h : n.layer.frame ? n.layer.frame->height : n.buffer_h;
        if (hit && ((w > 0 && (x < 0 || x >= w)) || (h > 0 && (y < 0 || y >= h)))) return false;
    }
    return true;
}

uint64_t HostSurfaceRegistry::copy_surface_control(uint64_t sc_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = surface_controls_.find(sc_id);
    if (it == surface_controls_.end() || !it->second) return 0;
    ++it->second->ref_count;
    return sc_id;
}

void HostSurfaceRegistry::update_default_buffer_size(uint64_t sc_id,
                                                     int32_t width,
                                                     int32_t height) {
    uint64_t resize_sid = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = surface_controls_.find(sc_id);
        if (it == surface_controls_.end() || !it->second) return;
        it->second->buffer_w = std::max<int32_t>(0, width);
        it->second->buffer_h = std::max<int32_t>(0, height);
        if (it->second->attached_bbq_id != 0) {
            auto bit = bbqs_.find(it->second->attached_bbq_id);
            if (bit != bbqs_.end() && bit->second && bit->second->surface_id != 0 &&
                width > 0 && height > 0) {
                bit->second->width = width;
                bit->second->height = height;
                resize_sid = bit->second->surface_id;
            }
        }
    }
    if (resize_sid != 0) {
        resize_child_surface(resize_sid, width, height);
    }
}

void HostSurfaceRegistry::disconnect_surface_control(uint64_t /*sc_id*/) {}

void HostSurfaceRegistry::release_surface_control(uint64_t sc_id) {
    if (sc_id == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = surface_controls_.find(sc_id);
    if (it == surface_controls_.end() || !it->second) return;
    if (it->second->ref_count > 1) {
        --it->second->ref_count;
        return;
    }
    surface_controls_.erase(it);
}

// ---- SurfaceControl.Transaction ----

uint64_t HostSurfaceRegistry::create_transaction() {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t id = next_tx_id_++;
    transactions_.emplace(id, std::make_unique<TransactionState>());
    return id;
}

void HostSurfaceRegistry::destroy_transaction(uint64_t tx_id) {
    if (tx_id == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end()) return;
    release_references_locked(*it->second);
    transactions_.erase(it);
}

void HostSurfaceRegistry::clear_transaction(uint64_t tx_id) {
    if (tx_id == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it != transactions_.end() && it->second) {
        release_references_locked(*it->second);
        *it->second = {};
    }
}

void HostSurfaceRegistry::merge_transaction(uint64_t dst_tx_id, uint64_t src_tx_id) {
    if (dst_tx_id == 0 || src_tx_id == 0 || dst_tx_id == src_tx_id) return;
    std::lock_guard<std::mutex> lock(mu_);
    auto dit = transactions_.find(dst_tx_id);
    auto sit = transactions_.find(src_tx_id);
    if (dit == transactions_.end() || sit == transactions_.end() || !dit->second || !sit->second) {
        return;
    }
    auto& dst = *dit->second;
    auto& src = *sit->second;
    for (auto& op : src.ops) enqueue_locked(dst, std::move(op));
    release_references_locked(src);
    dst.listeners.insert(dst.listeners.end(), src.listeners.begin(), src.listeners.end());
    if (src.desired) dst.desired = src.desired;
    if (src.vsync >= 0) dst.vsync = src.vsync;
    src = {};
}

void HostSurfaceRegistry::tx_buffer(uint64_t tx, uint64_t sc, ahb::Buffer* buffer, int fence) {
    TxOp op{};
    op.kind = TxOp::Kind::SetBuffer;
    op.sc_id = sc;
    op.buffer = std::make_shared<PendingBuffer>(buffer, fence);
    std::lock_guard lock(mu_);
    auto it = transactions_.find(tx);
    if (it == transactions_.end()) return;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_unset_buffer(uint64_t tx, uint64_t sc) {
    std::lock_guard lock(mu_);
    auto it = transactions_.find(tx);
    if (it == transactions_.end()) return;
    std::erase_if(it->second->ops, [=](const TxOp& op) {
        return op.sc_id == sc && op.kind == TxOp::Kind::SetBuffer;
    });
}

void HostSurfaceRegistry::enqueue_locked(TransactionState& state, TxOp op) {
    // AOSP Transactions retain their layer handles from the setter through
    // the callback, including across merge, delayed latch and client release.
    for (auto id : {op.sc_id, op.other_sc_id}) {
        if (!id) continue;
        auto it = surface_controls_.find(id);
        if (it != surface_controls_.end() && state.retained.insert(id).second)
            ++it->second->ref_count;
    }
    if (op.buffer) {
        // Drop superseded buffers and their acquire fences even across a merge.
        for (auto& prev : state.ops) {
            if (prev.sc_id == op.sc_id && prev.kind == op.kind) {
                prev.buffer = std::move(op.buffer);
                return;
            }
        }
    }
    state.ops.push_back(std::move(op));
}

void HostSurfaceRegistry::tx_edit(uint64_t tx, uint64_t sc, std::function<void(SurfaceLayer&)> edit) {
    std::lock_guard lock(mu_);
    auto it = transactions_.find(tx);
    if (it == transactions_.end()) return;
    TxOp op{};
    op.kind = TxOp::Kind::Edit;
    op.sc_id = sc;
    op.edit = std::move(edit);
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_timing(uint64_t tx, int64_t value, bool timeline) {
    std::lock_guard lock(mu_);
    auto it = transactions_.find(tx);
    if (it == transactions_.end()) return;
    if (timeline) it->second->vsync = value;
    else it->second->desired = value;
}

void HostSurfaceRegistry::tx_listener(uint64_t tx, TransactionListener listener) {
    if (!listener.function) return;
    std::lock_guard lock(mu_);
    auto it = transactions_.find(tx);
    if (it != transactions_.end()) it->second->listeners.push_back(listener);
}

void HostSurfaceRegistry::apply_transaction(uint64_t tx_id) {
    {
        std::lock_guard lock(mu_);
        auto it = transactions_.find(tx_id);
        if (it == transactions_.end()) return;
        auto& state = *it->second;
        if (state.ops.empty() && state.listeners.empty()) {
            release_references_locked(state);
            state = {};
            return;
        }
        auto submission = std::make_unique<Submission>();
        submission->state = std::move(state);
        state = {};
        submitted_.push_back(std::move(submission));
    }
    drain_submissions();
}

void HostSurfaceRegistry::release_references_locked(const TransactionState& state) {
    for (auto id : state.retained) {
        auto it = surface_controls_.find(id);
        if (it != surface_controls_.end() && --it->second->ref_count == 0)
            surface_controls_.erase(it);
    }
}

// Serialize scene updates while allowing callbacks to enqueue more work.
// Fence readiness is polled, never waited on under the lock. An unready
// layer must not block unrelated windows, or reorder edits to that layer.
void HostSurfaceRegistry::drain_submissions() {
    std::unique_lock lock(mu_);
    if (draining_) return;
    draining_ = true;
    while (!submitted_.empty()) {
        const auto now = now_monotonic_ns();
        std::unordered_set<uint64_t> blocked;
        auto next = std::find_if(submitted_.begin(), submitted_.end(), [&](auto& item) {
            auto& s = item->state;
            // SurfaceFlinger ignores timestamps more than one second in the future.
            bool wait = s.desired > now && s.desired - now < 1000000000LL;
            for (const auto& op : s.ops) {
                if (blocked.contains(op.sc_id) || blocked.contains(op.other_sc_id)) wait = true;
                if (!op.buffer) continue;
                auto sc = surface_controls_.find(op.sc_id);
                if (!op.buffer->ready() ||
                    (scene_hook_ && sc != surface_controls_.end() && sc->second->layer.back_pressure &&
                     sc->second->last_buffer_serial > presented_)) wait = true;
            }
            if (wait) blocked.insert(s.retained.begin(), s.retained.end());
            return !wait;
        });
        if (next == submitted_.end()) {
            draining_ = false;
            lock.unlock();
            notify_scene_invalidated(0, 0);
            return;
        }
        auto submission = std::move(*next);
        submitted_.erase(next);
        auto& state = submission->state;
        lock.unlock();
        latch(*submission);
        state.ops.clear();
        for (const auto& cb : state.listeners)
            if (!cb.complete) cb.function(cb.context, &submission->stats);
        const bool complete = std::any_of(state.listeners.begin(), state.listeners.end(),
                                           [](const auto& cb) { return cb.complete; });
        lock.lock();
        submission->serial = ++latched_;
        if (complete && scene_hook_ && !submission->stats.surfaces.empty()) {
            completing_.push_back(std::move(submission));
            lock.unlock();
            notify_scene_invalidated(0, 0);
            lock.lock();
        } else {
            if (complete) {
                lock.unlock();
                for (const auto& cb : state.listeners)
                    if (cb.complete) cb.function(cb.context, &submission->stats);
                lock.lock();
            }
            release_references_locked(submission->state);
        }
    }
    draining_ = false;
}

uint64_t HostSurfaceRegistry::begin_frame() {
    drain_submissions();
    std::lock_guard lock(mu_);
    return latched_;
}

void HostSurfaceRegistry::frame_committed(uint64_t serial) {
    std::unique_lock lock(mu_);
    presented_ = std::max(presented_, std::min(serial, latched_));
    while (!completing_.empty() && completing_.front()->serial <= serial) {
        auto done = std::move(completing_.front());
        completing_.pop_front();
        lock.unlock();
        for (const auto& cb : done->state.listeners)
            if (cb.complete) cb.function(cb.context, &done->stats);
        lock.lock();
        release_references_locked(done->state);
    }
}

void HostSurfaceRegistry::latch(Submission& submission) {
    auto& stats = submission.stats;
    auto& ops = submission.state.ops;
    std::unordered_map<uint64_t, std::shared_ptr<const FrameSnapshot>> buffers;
    for (const auto& op : ops) {
        if (op.buffer) buffers[op.sc_id] = op.buffer->latch(now_monotonic_ns());
    }
    std::vector<std::pair<uint64_t, std::pair<int32_t, int32_t>>> pending_resizes;
    bool touched_scene = false;
    uint64_t invalidate_root = 0;

    {
        std::lock_guard<std::mutex> lock(mu_);
        stats.latch_time = now_monotonic_ns();

        for (const auto& op : ops) {
            auto sit = surface_controls_.find(op.sc_id);
            if (sit == surface_controls_.end() || !sit->second) continue;
            auto& sc = *sit->second;
            auto seen = std::find_if(stats.surfaces.begin(), stats.surfaces.end(),
                                     [&](const auto& s) { return s.id == op.sc_id; });
            if (seen == stats.surfaces.end()) {
                auto it = buffers.find(op.sc_id);
                const int64_t acquired = it != buffers.end() && it->second
                        ? it->second->timestamp_ns : -1;
                stats.surfaces.push_back({op.sc_id, acquired});
            }
            if (submission.state.vsync >= 0) sc.layer.vsync_id = submission.state.vsync;
            touched_scene = true;
            if (invalidate_root == 0) {
                invalidate_root = find_root_sc_locked(op.sc_id);
            }
            switch (op.kind) {
                case TxOp::Kind::SetLayer:
                    sc.layer_z = op.i0;
                    sc.relative_z_parent_id = 0;
                    sc.has_explicit_z = true;
                    break;
                case TxOp::Kind::SetRelativeLayer:
                    sc.relative_z_parent_id = op.other_sc_id;
                    sc.layer_z = op.i0;
                    sc.has_explicit_z = true;
                    break;
                case TxOp::Kind::SetPosition:
                    sc.pos_x = op.f0;
                    sc.pos_y = op.f1;
                    break;
                case TxOp::Kind::SetMatrix: {
                    // Preserve effective axis lengths under rotation/reflection/shear so a 90-degree
                    // rotation (dsdx=dsdy=0) does not collapse computed dimensions to zero.
                    const float sx = std::hypot(op.f0, op.f1);
                    const float sy = std::hypot(op.f2, op.f3);
                    sc.scale_x = (sx > 1e-6f) ? sx : std::abs(op.f0);
                    sc.scale_y = (sy > 1e-6f) ? sy : std::abs(op.f3);
                    break;
                }
                case TxOp::Kind::SetCrop:
                    sc.crop_l = op.i0;
                    sc.crop_t = op.i1;
                    sc.crop_r = op.i2;
                    sc.crop_b = op.i3;
                    sc.has_crop = (op.i2 > op.i0 && op.i3 > op.i1);
                    break;
                case TxOp::Kind::SetAlpha:
                    sc.alpha = std::clamp(op.f0, 0.0f, 1.0f);
                    break;
                case TxOp::Kind::SetFlags:
                    if ((op.u1 & kSurfaceTxHiddenFlag) != 0) {
                        sc.hidden = (op.u0 & kSurfaceTxHiddenFlag) != 0;
                    }
                    if ((op.u1 & kSurfaceTxOpaqueFlag) != 0) {
                        sc.opaque = (op.u0 & kSurfaceTxOpaqueFlag) != 0;
                        sc.layer.dirty = true;
                    }
                    break;
                case TxOp::Kind::Reparent:
                    sc.parent_id = op.other_sc_id;
                    if (op.other_sc_id == 0) {
                        sc.removed = true;
                    } else {
                        sc.removed = false;
                    }
                    break;
                case TxOp::Kind::Remove:
                    sc.removed = true;
                    sc.parent_id = 0;
                    break;
                case TxOp::Kind::SetBufferSize:
                    sc.buffer_w = std::max<int32_t>(0, op.i0);
                    sc.buffer_h = std::max<int32_t>(0, op.i1);
                    if (sc.attached_bbq_id != 0 && op.i0 > 0 && op.i1 > 0) {
                        auto bit = bbqs_.find(sc.attached_bbq_id);
                        if (bit != bbqs_.end() && bit->second && bit->second->surface_id != 0) {
                            bit->second->width = op.i0;
                            bit->second->height = op.i1;
                            pending_resizes.emplace_back(bit->second->surface_id,
                                                         std::make_pair(op.i0, op.i1));
                        }
                    }
                    break;
                case TxOp::Kind::SetDestinationFrame:
                    sc.dest_w = std::max<int32_t>(0, op.i0);
                    sc.dest_h = std::max<int32_t>(0, op.i1);
                    break;
                case TxOp::Kind::SetColor:
                    sc.has_color = true;
                    sc.color_r = op.f0;
                    sc.color_g = op.f1;
                    sc.color_b = op.f2;
                    break;
                case TxOp::Kind::SetCornerRadius:
                    sc.corner_radius = std::max(0.0f, op.f0);
                    break;
                case TxOp::Kind::SetBuffer:
                    sc.last_buffer_serial = latched_ + 1;
                    sc.layer.source = std::move(buffers[op.sc_id]);
                    sc.layer.dirty = true;
                    break;
                case TxOp::Kind::Edit:
                    op.edit(sc.layer);
                    break;
            }
        }
        for (const auto& item : stats.surfaces) {
            auto& node = *surface_controls_.at(item.id);
            if (node.layer.dirty) node.layer.rebuild(node.opaque, next_order_++);
        }
    }

    for (const auto& [sid, wh] : pending_resizes) {
        resize_child_surface(sid, wh.first, wh.second);
    }
    if (touched_scene) {
        notify_scene_invalidated(invalidate_root, 0);
    }
}

void HostSurfaceRegistry::tx_set_layer(uint64_t tx_id, uint64_t sc_id, int32_t z) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetLayer;
    op.sc_id = sc_id;
    op.i0 = z;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_relative_layer(uint64_t tx_id,
                                                uint64_t sc_id,
                                                uint64_t rel_sc_id,
                                                int32_t z) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetRelativeLayer;
    op.sc_id = sc_id;
    op.other_sc_id = rel_sc_id;
    op.i0 = z;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_position(uint64_t tx_id, uint64_t sc_id, float x, float y) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetPosition;
    op.sc_id = sc_id;
    op.f0 = x;
    op.f1 = y;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_matrix(uint64_t tx_id,
                                        uint64_t sc_id,
                                        float dsdx,
                                        float dtdx,
                                        float dtdy,
                                        float dsdy) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetMatrix;
    op.sc_id = sc_id;
    op.f0 = dsdx;
    op.f1 = dtdx;
    op.f2 = dtdy;
    op.f3 = dsdy;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_crop(uint64_t tx_id,
                                      uint64_t sc_id,
                                      int32_t l,
                                      int32_t t,
                                      int32_t r,
                                      int32_t b) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetCrop;
    op.sc_id = sc_id;
    op.i0 = l;
    op.i1 = t;
    op.i2 = r;
    op.i3 = b;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_alpha(uint64_t tx_id, uint64_t sc_id, float alpha) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetAlpha;
    op.sc_id = sc_id;
    op.f0 = alpha;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_flags(uint64_t tx_id,
                                       uint64_t sc_id,
                                       uint32_t flags,
                                       uint32_t mask) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetFlags;
    op.sc_id = sc_id;
    op.u0 = flags;
    op.u1 = mask;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_reparent(uint64_t tx_id, uint64_t sc_id, uint64_t new_parent_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::Reparent;
    op.sc_id = sc_id;
    op.other_sc_id = new_parent_id;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_remove(uint64_t tx_id, uint64_t sc_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::Remove;
    op.sc_id = sc_id;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_buffer_size(uint64_t tx_id, uint64_t sc_id, int32_t w, int32_t h) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetBufferSize;
    op.sc_id = sc_id;
    op.i0 = w;
    op.i1 = h;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_destination_frame(uint64_t tx_id,
                                                   uint64_t sc_id,
                                                   int32_t w,
                                                   int32_t h) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetDestinationFrame;
    op.sc_id = sc_id;
    op.i0 = w;
    op.i1 = h;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_color(uint64_t tx_id,
                                       uint64_t sc_id,
                                       float r,
                                       float g,
                                       float b) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetColor;
    op.sc_id = sc_id;
    op.f0 = r;
    op.f1 = g;
    op.f2 = b;
    enqueue_locked(*it->second, std::move(op));
}

void HostSurfaceRegistry::tx_set_corner_radius(uint64_t tx_id, uint64_t sc_id, float radius) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = transactions_.find(tx_id);
    if (it == transactions_.end() || !it->second) return;
    TxOp op{};
    op.kind = TxOp::Kind::SetCornerRadius;
    op.sc_id = sc_id;
    op.f0 = radius;
    enqueue_locked(*it->second, std::move(op));
}

// ---- BLASTBufferQueue ----

uint64_t HostSurfaceRegistry::create_bbq(const std::string& name, bool update_destination_frame) {
    uint64_t bbq_id = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        bbq_id = next_bbq_id_++;
        auto entry = std::make_shared<BlastQueueEntry>();
        entry->id = bbq_id;
        entry->name = name;
        entry->update_destination_frame = update_destination_frame;
        bbqs_.emplace(bbq_id, std::move(entry));
    }
    const uint64_t surf_id =
        create_child_surface(1, 1, ChildSurfaceKind::SurfaceViewLayer, bbq_id, nullptr, nullptr);
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = bbqs_.find(bbq_id);
        if (it != bbqs_.end() && it->second) {
            it->second->surface_id = surf_id;
        }
    }
    return bbq_id;
}

void HostSurfaceRegistry::update_bbq(uint64_t bbq_id,
                                     uint64_t sc_id,
                                     int32_t width,
                                     int32_t height,
                                     int32_t format) {
    uint64_t surf_id = 0;
    const int32_t w = std::max<int32_t>(1, width);
    const int32_t h = std::max<int32_t>(1, height);
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto bit = bbqs_.find(bbq_id);
        if (bit == bbqs_.end() || !bit->second || bit->second->destroyed) return;
        auto& bbq = *bit->second;
        if (bbq.sc_id != 0 && bbq.sc_id != sc_id) {
            auto old_sc = surface_controls_.find(bbq.sc_id);
            if (old_sc != surface_controls_.end() && old_sc->second &&
                old_sc->second->attached_bbq_id == bbq_id) {
                old_sc->second->attached_bbq_id = 0;
            }
        }
        bbq.sc_id = sc_id;
        bbq.width = w;
        bbq.height = h;
        bbq.format = format;
        surf_id = bbq.surface_id;
        auto sc_it = surface_controls_.find(sc_id);
        if (sc_it != surface_controls_.end() && sc_it->second) {
            sc_it->second->attached_bbq_id = bbq_id;
            sc_it->second->buffer_w = w;
            sc_it->second->buffer_h = h;
            if (bbq.update_destination_frame) {
                sc_it->second->dest_w = w;
                sc_it->second->dest_h = h;
            }
        }
    }
    if (surf_id != 0) {
        resize_child_surface(surf_id, w, h);
    }
}

bool HostSurfaceRegistry::is_same_surface_control(uint64_t bbq_id, uint64_t sc_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto bit = bbqs_.find(bbq_id);
    return bit != bbqs_.end() && bit->second && bit->second->sc_id == sc_id;
}

uint64_t HostSurfaceRegistry::get_bbq_surface_id(uint64_t bbq_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto bit = bbqs_.find(bbq_id);
    if (bit == bbqs_.end() || !bit->second || bit->second->destroyed) return 0;
    return bit->second->surface_id;
}

uint64_t HostSurfaceRegistry::get_bbq_last_frame_num(uint64_t bbq_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto bit = bbqs_.find(bbq_id);
    if (bit == bbqs_.end() || !bit->second) return 0;
    return bit->second->last_frame_num;
}

void HostSurfaceRegistry::destroy_bbq(uint64_t bbq_id) {
    if (bbq_id == 0) return;
    uint64_t surf_id = 0;
    uint64_t root_sc = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto bit = bbqs_.find(bbq_id);
        if (bit == bbqs_.end() || !bit->second) return;
        bit->second->destroyed = true;
        surf_id = bit->second->surface_id;
        if (bit->second->sc_id != 0) {
            root_sc = find_root_sc_locked(bit->second->sc_id);
            auto sc_it = surface_controls_.find(bit->second->sc_id);
            if (sc_it != surface_controls_.end() && sc_it->second &&
                sc_it->second->attached_bbq_id == bbq_id) {
                sc_it->second->attached_bbq_id = 0;
            }
        }
        bbqs_.erase(bit);
    }
    if (surf_id != 0) {
        destroy_child_surface(surf_id);
    }
    notify_scene_invalidated(root_sc, surf_id);
}

uint64_t HostSurfaceRegistry::find_root_sc_locked(uint64_t sc_id) const {
    uint64_t cur = sc_id;
    for (int depth = 0; depth < 16 && cur != 0; ++depth) {
        auto it = surface_controls_.find(cur);
        if (it == surface_controls_.end() || !it->second) break;
        if (it->second->parent_id == 0) return cur;
        cur = it->second->parent_id;
    }
    return cur;
}

std::vector<CompositedLayer> HostSurfaceRegistry::snapshot_composited_layers(
    uint64_t root_sc_id) const {
    struct RankedLayer {
        CompositedLayer layer;
        uint64_t creation_order = 0;
    };
    std::vector<RankedLayer> ranked;

    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [sc_id, sc_ptr] : surface_controls_) {
            if (!sc_ptr || sc_ptr->removed) continue;
            const auto& state = sc_ptr->layer;
            const bool direct = state.frame || state.has_color;
            if (!direct && sc_ptr->attached_bbq_id == 0) continue;
            auto bit = bbqs_.find(sc_ptr->attached_bbq_id);
            if (!direct && (bit == bbqs_.end() || !bit->second || bit->second->destroyed)) {
                continue;
            }
            BlastQueueEntry local{};
            if (direct) {
                local.surface_id = kDirectLayer | sc_id;
                local.width = state.frame ? state.frame->width : sc_ptr->crop_r;
                local.height = state.frame ? state.frame->height : sc_ptr->crop_b;
            }
            const auto& bbq = direct ? local : *bit->second;

            // Walk ancestor chain to verify root membership and accumulate visibility/transform/Z.
            bool belongs = (root_sc_id == 0);
            bool any_hidden = false;
            bool any_removed = false;
            float acc_x = 0.0f;
            float acc_y = 0.0f;
            float acc_sx = 1.0f;
            float acc_sy = 1.0f;
            float acc_alpha = 1.0f;
            int32_t eff_z = direct ? 0 : -2;
            bool found_z = false;
            bool has_crop = false;
            int32_t cl = 0, ct = 0, cr = 0, cb = 0;
            LayerClip clip{};
            float corner_radius = 0.0f;
            uint64_t container_sc_id = sc_ptr->parent_id;

            uint64_t cur = sc_id;
            for (int depth = 0; depth < 16 && cur != 0; ++depth) {
                auto cit = surface_controls_.find(cur);
                if (cit == surface_controls_.end() || !cit->second) break;
                const auto& node = *cit->second;
                if (cur == root_sc_id) {
                    belongs = true;
                    break;
                }
                if (node.removed) {
                    any_removed = true;
                    break;
                }
                if (node.hidden) {
                    any_hidden = true;
                }
                acc_x = acc_x * node.scale_x + node.pos_x;
                acc_y = acc_y * node.scale_y + node.pos_y;
                acc_sx *= node.scale_x;
                acc_sy *= node.scale_y;
                acc_alpha *= node.alpha;
                if (!found_z && node.has_explicit_z) {
                    eff_z = node.layer_z;
                    found_z = true;
                }
                if (node.has_crop) {
                    LayerClip local_crop{double(node.crop_l), double(node.crop_t),
                                         double(node.crop_r), double(node.crop_b)};
                    if (has_crop) clip.intersect(local_crop);
                    else clip = local_crop;
                    has_crop = true;
                }
                if (has_crop) clip.transform(node.scale_x, node.scale_y, node.pos_x, node.pos_y);
                if (corner_radius <= 0.0f && node.corner_radius > 0.0f) {
                    corner_radius = node.corner_radius;
                }
                if (node.relative_z_parent_id == root_sc_id && root_sc_id != 0) {
                    belongs = true;
                }
                cur = node.parent_id;
            }
            if (!belongs || any_removed || any_hidden || acc_alpha <= 0.001f) {
                continue;
            }

            // Look for sibling color background layer under the SurfaceView container.
            bool has_bg = false;
            uint32_t bg_argb = 0xFF000000u;
            if (direct && state.has_color) {
                has_bg = true;
                const auto a = uint32_t(std::lround(255.f * state.color_alpha));
                bg_argb = (a << 24) | (float_rgb_to_argb(state.red, state.green, state.blue) & 0xffffffu);
            } else if (!direct && container_sc_id != 0) {
                for (const auto& [other_id, other_ptr] : surface_controls_) {
                    if (!other_ptr || other_id == sc_id || other_ptr->removed || other_ptr->hidden) {
                        continue;
                    }
                    if (other_ptr->parent_id == container_sc_id && other_ptr->is_color_layer) {
                        has_bg = true;
                        bg_argb = other_ptr->has_color
                                      ? float_rgb_to_argb(other_ptr->color_r, other_ptr->color_g,
                                                          other_ptr->color_b)
                                      : 0xFF000000u;
                        break;
                    }
                }
            }

            std::shared_ptr<const FrameSnapshot> frame = state.frame;
            auto cs_it = child_surfaces_.find(bbq.surface_id);
            if (cs_it != child_surfaces_.end() && cs_it->second) {
                frame = cs_it->second->latest_frame;
            }

            const int32_t base_w = sc_ptr->dest_w > 0
                                       ? sc_ptr->dest_w
                                       : (sc_ptr->buffer_w > 0 ? sc_ptr->buffer_w : bbq.width);
            const int32_t base_h = sc_ptr->dest_h > 0
                                       ? sc_ptr->dest_h
                                       : (sc_ptr->buffer_h > 0 ? sc_ptr->buffer_h : bbq.height);
            float dst_w = static_cast<float>(std::max<int32_t>(1, base_w)) * std::abs(acc_sx);
            float dst_h = static_cast<float>(std::max<int32_t>(1, base_h)) * std::abs(acc_sy);

            if (has_crop) {
                clip.transform(1, 1, -acc_x, -acc_y);
                clip.intersect({0, 0, dst_w, dst_h});
                if (!(clip.l < clip.r && clip.t < clip.b)) continue;
                auto pixel = [](double v) {
                    return int32_t(std::min(std::round(v), double(INT32_MAX)));
                };
                cl = pixel(clip.l);
                ct = pixel(clip.t);
                cr = pixel(clip.r);
                cb = pixel(clip.b);
                if (cl >= cr || ct >= cb) continue;
            }

            CompositedLayer clayer;
            clayer.sc_id = sc_id;
            clayer.bbq_id = bbq.id;
            clayer.surface_id = bbq.surface_id;
            clayer.name = sc_ptr->name;
            clayer.x = acc_x;
            clayer.y = acc_y;
            clayer.width = dst_w;
            clayer.height = dst_h;
            clayer.has_crop = has_crop;
            clayer.crop_l = cl;
            clayer.crop_t = ct;
            clayer.crop_r = cr;
            clayer.crop_b = cb;
            clayer.alpha = acc_alpha;
            clayer.corner_radius = corner_radius;
            clayer.z_order = eff_z;
            clayer.opaque = sc_ptr->opaque;
            clayer.has_bg_color = has_bg;
            clayer.bg_color_argb = bg_argb;
            clayer.frame = std::move(frame);

            ranked.push_back(RankedLayer{std::move(clayer), sc_ptr->creation_order});
        }
    }

    std::sort(ranked.begin(), ranked.end(), [](const RankedLayer& a, const RankedLayer& b) {
        if (a.layer.z_order != b.layer.z_order) return a.layer.z_order < b.layer.z_order;
        return a.creation_order < b.creation_order;
    });

    std::vector<CompositedLayer> out;
    out.reserve(ranked.size());
    for (auto& r : ranked) {
        out.push_back(std::move(r.layer));
    }
    return out;
}

SurfaceRegistryStats HostSurfaceRegistry::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    SurfaceRegistryStats st = buffer_stats_;
    st.live_surface_controls = surface_controls_.size();
    st.live_transactions = transactions_.size();
    st.live_bbqs = bbqs_.size();
    st.live_child_surfaces = child_surfaces_.size();
    st.child_frames_published = child_frames_published_;
    return st;
}

void HostSurfaceRegistry::reset_for_teardown() {
    std::vector<uint64_t> surface_ids;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [sid, _] : child_surfaces_) {
            surface_ids.push_back(sid);
        }
        bbqs_.clear();
        transactions_.clear();
        submitted_.clear();
        completing_.clear();
        presented_ = latched_ = 0;
        surface_controls_.clear();
        native_ptr_to_surface_id_.clear();
        scene_hook_ = nullptr;
        vulkan_hook_ = nullptr;
        scene_hook_userdata_ = nullptr;
    }
    for (uint64_t sid : surface_ids) {
        destroy_child_surface(sid);
    }
}

}  // namespace artlet::gfx
