#pragma once

#include <jni.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "graphics/hardware_buffer.hpp"
#include "graphics/host_surface_registry.hpp"

namespace artlet::runtime::art::media {

struct ImagePlaneView {
    void* data = nullptr;
    size_t length = 0;
    int32_t row_stride = 0;
    int32_t pixel_stride = 0;
};

struct ImageSlot {
    uint64_t slot_id = 0;
    uint64_t reader_id = 0;
    gfx::ahb::Buffer* buffer = nullptr;
    int64_t timestamp_ns = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t hal_format = 0;
    int32_t dataspace = 0;
    size_t payload_bytes = 0;
    bool planes_locked = false;

    ~ImageSlot();
};

class ImageReaderRegistry {
public:
    static ImageReaderRegistry& instance();

    // Creates a new ImageReader queue + backing HWUI child surface.
    // Takes ownership of weak_ref_global (a JNI global ref to WeakReference<ImageReader>).
    uint64_t create_reader(int32_t width,
                           int32_t height,
                           int32_t max_images,
                           uint64_t usage,
                           int32_t hal_format,
                           int32_t dataspace,
                           jobject weak_ref_global,
                           std::string* error = nullptr);

    uint64_t surface_id_for_reader(uint64_t reader_id) const;
    bool is_reader_surface(uint64_t surface_id) const;
    bool reader_format_for_surface(uint64_t surface_id,
                                   int32_t* out_hal_format,
                                   int32_t* out_width,
                                   int32_t* out_height) const;

    // Frame delivery sinks (called by camera frame router or child-surface RGBA hook).
    bool enqueue_nv12(uint64_t surface_id,
                      const uint8_t* y_plane,
                      size_t y_stride,
                      const uint8_t* uv_interleaved,
                      size_t uv_stride,
                      int32_t width,
                      int32_t height,
                      int64_t timestamp_ns,
                      bool allow_drop_oldest);

    bool enqueue_rgba(uint64_t surface_id,
                      const uint8_t* rgba,
                      int32_t width,
                      int32_t height,
                      int32_t stride_bytes,
                      int64_t timestamp_ns,
                      bool allow_drop_oldest);

    bool enqueue_jpeg(uint64_t surface_id,
                      const uint8_t* jpeg_bytes,
                      size_t jpeg_len,
                      int32_t width,
                      int32_t height,
                      int64_t timestamp_ns);

    // ImageReader consumer operations.
    // Returns 0 (ACQUIRE_SUCCESS), 1 (ACQUIRE_NO_BUFS), or 2 (ACQUIRE_MAX_IMAGES).
    int32_t acquire_next(uint64_t reader_id, std::shared_ptr<ImageSlot>* out_slot);
    std::shared_ptr<ImageSlot> find_acquired_slot(uint64_t slot_id) const;
    bool lock_slot_planes(uint64_t slot_id, std::vector<ImagePlaneView>* out_planes);
    gfx::ahb::Buffer* retain_slot_hardware_buffer(uint64_t slot_id);
    void release_image(uint64_t reader_id, uint64_t slot_id);
    void discard_free_buffers(uint64_t reader_id);
    void close_reader(uint64_t reader_id);

    // Notification callback wiring (set by image_reader_jni.cpp).
    using PostEventFn = void (*)(jobject weak_ref_global);
    using ReleaseRefFn = void (*)(jobject weak_ref_global);
    using DetachThreadFn = void (*)();
    void set_jni_callbacks(PostEventFn post_fn,
                           ReleaseRefFn release_fn,
                           DetachThreadFn detach_fn = nullptr);

    void shutdown();

private:
    ImageReaderRegistry() = default;

    // Shared notification state serialized exclusively on the single notification
    // dispatcher thread so ImageReader.close() never deadlocks with HWUI callbacks
    // and weak_ref_global is never deleted concurrently with postEventFromNative().
    struct NotificationHandle {
        jobject weak_ref_global = nullptr;
        std::atomic<bool> closed{false};
    };

    struct NotificationItem {
        std::shared_ptr<NotificationHandle> handle;
        bool is_release = false;
    };

    struct ReaderState {
        uint64_t id = 0;
        uint64_t surface_id = 0;
        int32_t width = 0;
        int32_t height = 0;
        int32_t max_images = 1;
        uint64_t logical_usage = 0;
        int32_t hal_format = 0;
        int32_t dataspace = 0;
        std::shared_ptr<NotificationHandle> notify_handle;

        std::mutex mu;
        std::deque<std::shared_ptr<ImageSlot>> pending;
        std::unordered_map<uint64_t, std::shared_ptr<ImageSlot>> acquired;
        std::vector<gfx::ahb::Buffer*> free_pool;
        bool closed = false;
    };

    void ensure_notify_thread_locked();
    void enqueue_notification(std::shared_ptr<NotificationHandle> handle, bool is_release);
    void notify_loop();

    std::shared_ptr<ReaderState> find_reader(uint64_t reader_id) const;
    std::shared_ptr<ReaderState> find_reader_by_surface(uint64_t surface_id) const;

    bool commit_slot(const std::shared_ptr<ReaderState>& reader,
                     std::shared_ptr<ImageSlot> slot,
                     bool allow_drop_oldest);

    gfx::ahb::Buffer* acquire_or_allocate_buffer(ReaderState& reader,
                                                 int32_t ahb_format,
                                                 int32_t ahb_w,
                                                 int32_t ahb_h,
                                                 uint64_t ahb_usage);

    static void on_child_surface_rgba_trampoline(uint64_t surface_id,
                                                 uint64_t owner_id,
                                                 const std::shared_ptr<const gfx::FrameSnapshot>& frame,
                                                 void* userdata);

    mutable std::mutex registry_mu_;
    uint64_t next_reader_id_ = 1;
    uint64_t next_slot_id_ = 1;
    std::unordered_map<uint64_t, std::shared_ptr<ReaderState>> readers_by_id_;
    std::unordered_map<uint64_t, std::shared_ptr<ReaderState>> readers_by_surface_;
    std::unordered_map<uint64_t, std::shared_ptr<ImageSlot>> active_slots_;
    PostEventFn post_event_fn_ = nullptr;
    ReleaseRefFn release_ref_fn_ = nullptr;
    DetachThreadFn detach_thread_fn_ = nullptr;

    std::mutex notify_mu_;
    std::condition_variable notify_cv_;
    std::deque<NotificationItem> notify_queue_;
    bool notify_stop_ = false;
    std::thread notify_thread_;
};

// Registers JNI methods for android.media.ImageReader and android.media.ImageReader$SurfaceImage.
bool register_image_reader_jni(JNIEnv* env, std::string* error);
void shutdown_image_reader_jni(JavaVM* vm);

}  // namespace artlet::runtime::art::media
