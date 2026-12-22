#include "runtime/media/image_reader_queue.hpp"

#include "graphics/host_surface_registry.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace artlet::runtime::art::media {
namespace {

constexpr int32_t kHalRgba8888 = 0x01;
constexpr int32_t kHalRgbx8888 = 0x02;
constexpr int32_t kHalBlob = 0x21;
constexpr int32_t kHalPrivate = 0x22;
constexpr int32_t kHalYuv420888 = 0x23;
// Android HAL_DATASPACE_V0_JFIF (BT.601 full-range, used for standard JPEG BLOB).
constexpr int32_t kDataspaceJfif = (2 << 16) | (3 << 22) | (1 << 27);

bool is_supported_blob_dataspace(int32_t dataspace) {
    return dataspace == 0 || dataspace == kDataspaceJfif;
}

constexpr uint64_t kUsageCpuReadOften = 0x3u;
constexpr uint64_t kUsageCpuWriteOften = 0x30u;
constexpr uint64_t kUsageGpuSampled = 0x100u;
constexpr uint64_t kUsageProtected = 0x4000u;

constexpr int32_t kAcquireSuccess = 0;
constexpr int32_t kAcquireNoBufs = 1;
constexpr int32_t kAcquireMaxImages = 2;

constexpr size_t kMaxBlobBytes = 32u * 1024u * 1024u;
constexpr int32_t kMaxDim = 4096;

uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

// Full-range BT.601 (JFIF) RGBA8888 -> NV12 conversion with 2x2 chroma averaging.
void rgba_to_nv12(const uint8_t* rgba,
                  int32_t src_stride,
                  int32_t width,
                  int32_t height,
                  uint8_t* y_dst,
                  int32_t y_stride,
                  uint8_t* uv_dst,
                  int32_t uv_stride) {
    for (int32_t y = 0; y < height; ++y) {
        const uint8_t* row = rgba + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
        uint8_t* y_row = y_dst + static_cast<size_t>(y) * static_cast<size_t>(y_stride);
        for (int32_t x = 0; x < width; ++x) {
            const int r = row[x * 4 + 0];
            const int g = row[x * 4 + 1];
            const int b = row[x * 4 + 2];
            const int luma = ((77 * r + 150 * g + 29 * b + 128) >> 8);
            y_row[x] = clamp_u8(luma);
        }
    }
    for (int32_t y = 0; y < height; y += 2) {
        const uint8_t* row0 = rgba + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
        const uint8_t* row1 =
            rgba + static_cast<size_t>(std::min(y + 1, height - 1)) * static_cast<size_t>(src_stride);
        uint8_t* uv_row = uv_dst + static_cast<size_t>(y / 2) * static_cast<size_t>(uv_stride);
        for (int32_t x = 0; x < width; x += 2) {
            const int x1 = std::min(x + 1, width - 1);
            const int r = (row0[x * 4 + 0] + row0[x1 * 4 + 0] +
                           row1[x * 4 + 0] + row1[x1 * 4 + 0] + 2) >> 2;
            const int g = (row0[x * 4 + 1] + row0[x1 * 4 + 1] +
                           row1[x * 4 + 1] + row1[x1 * 4 + 1] + 2) >> 2;
            const int b = (row0[x * 4 + 2] + row0[x1 * 4 + 2] +
                           row1[x * 4 + 2] + row1[x1 * 4 + 2] + 2) >> 2;
            const int cb = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
            const int cr = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
            uv_row[x + 0] = clamp_u8(cb);
            uv_row[x + 1] = clamp_u8(cr);
        }
    }
}

uint64_t sanitize_ahb_usage(int32_t ahb_format, uint64_t logical_usage) {
    uint64_t u = kUsageCpuReadOften | kUsageCpuWriteOften;
    if (ahb_format == kHalRgba8888 && (logical_usage & kUsageGpuSampled)) {
        u |= kUsageGpuSampled;
    }
    return u;
}

}  // namespace

ImageSlot::~ImageSlot() {
    if (buffer) {
        if (planes_locked) {
            gfx::ahb::unlock(buffer, nullptr);
            planes_locked = false;
        }
        gfx::ahb::release(buffer);
        buffer = nullptr;
    }
}

ImageReaderRegistry& ImageReaderRegistry::instance() {
    static ImageReaderRegistry* reg = new ImageReaderRegistry();
    return *reg;
}

void ImageReaderRegistry::set_jni_callbacks(PostEventFn post_fn,
                                            ReleaseRefFn release_fn,
                                            DetachThreadFn detach_fn) {
    std::lock_guard<std::mutex> lock(registry_mu_);
    post_event_fn_ = post_fn;
    release_ref_fn_ = release_fn;
    detach_thread_fn_ = detach_fn;
}

void ImageReaderRegistry::ensure_notify_thread_locked() {
    if (!notify_thread_.joinable()) {
        notify_stop_ = false;
        notify_thread_ = std::thread(&ImageReaderRegistry::notify_loop, this);
    }
}

void ImageReaderRegistry::enqueue_notification(std::shared_ptr<NotificationHandle> handle,
                                               bool is_release) {
    if (!handle) return;
    std::lock_guard<std::mutex> lock(notify_mu_);
    if (notify_stop_ && !is_release) return;
    ensure_notify_thread_locked();
    notify_queue_.push_back(NotificationItem{std::move(handle), is_release});
    notify_cv_.notify_one();
}

void ImageReaderRegistry::notify_loop() {
    for (;;) {
        NotificationItem item;
        {
            std::unique_lock<std::mutex> lock(notify_mu_);
            notify_cv_.wait(lock, [this]() { return notify_stop_ || !notify_queue_.empty(); });
            if (notify_queue_.empty()) {
                if (notify_stop_) break;
                continue;
            }
            item = std::move(notify_queue_.front());
            notify_queue_.pop_front();
        }
        if (!item.handle) continue;

        PostEventFn post_fn = nullptr;
        ReleaseRefFn release_fn = nullptr;
        {
            std::lock_guard<std::mutex> lock(registry_mu_);
            post_fn = post_event_fn_;
            release_fn = release_ref_fn_;
        }

        if (item.is_release) {
            jobject ref = item.handle->weak_ref_global;
            item.handle->weak_ref_global = nullptr;
            if (ref && release_fn) {
                release_fn(ref);
            }
        } else if (!item.handle->closed.load(std::memory_order_acquire)) {
            jobject ref = item.handle->weak_ref_global;
            if (ref && post_fn) {
                post_fn(ref);
            }
        }
    }

    DetachThreadFn detach_fn = nullptr;
    {
        std::lock_guard<std::mutex> lock(registry_mu_);
        detach_fn = detach_thread_fn_;
    }
    if (detach_fn) {
        detach_fn();
    }
}

void ImageReaderRegistry::on_child_surface_rgba_trampoline(
    uint64_t surface_id,
    uint64_t /*owner_id*/,
    const std::shared_ptr<const gfx::FrameSnapshot>& frame,
    void* /*userdata*/) {
    if (!frame || frame->rgba.empty() || frame->width <= 0 || frame->height <= 0) return;
    ImageReaderRegistry::instance().enqueue_rgba(
        surface_id,
        frame->rgba.data(),
        frame->width,
        frame->height,
        frame->width * 4,
        frame->timestamp_ns,
        true);
}

uint64_t ImageReaderRegistry::create_reader(int32_t width,
                                            int32_t height,
                                            int32_t max_images,
                                            uint64_t usage,
                                            int32_t hal_format,
                                            int32_t dataspace,
                                            jobject weak_ref_global,
                                            std::string* error) {
    if (width <= 0 || height <= 0 || width > kMaxDim || height > kMaxDim || max_images <= 0) {
        if (error) *error = "Invalid ImageReader dimensions or maxImages";
        return 0;
    }
    if ((usage & kUsageProtected) != 0) {
        if (error) *error = "Protected ImageReader buffers are not supported";
        return 0;
    }
    if (hal_format != kHalYuv420888 && hal_format != kHalBlob &&
        hal_format != kHalRgba8888 && hal_format != kHalRgbx8888 &&
        hal_format != kHalPrivate) {
        if (error) *error = "Unsupported ImageReader HAL format";
        return 0;
    }
    if (hal_format == kHalBlob && !is_supported_blob_dataspace(dataspace)) {
        if (error) *error = "Unsupported BLOB ImageReader dataspace (only JPEG is supported)";
        return 0;
    }
    if (hal_format == kHalYuv420888 && ((width & 1) != 0 || (height & 1) != 0)) {
        if (error) *error = "YUV_420_888 ImageReader dimensions must be even";
        return 0;
    }

    auto state = std::make_shared<ReaderState>();
    state->width = width;
    state->height = height;
    state->max_images = std::min(max_images, 64);
    state->logical_usage = (usage != 0) ? usage : kUsageCpuReadOften;
    state->hal_format = hal_format;
    state->dataspace = dataspace;
    state->notify_handle = std::make_shared<NotificationHandle>();
    state->notify_handle->weak_ref_global = weak_ref_global;

    uint64_t reader_id = 0;
    {
        std::lock_guard<std::mutex> lock(registry_mu_);
        reader_id = next_reader_id_++;
        state->id = reader_id;
    }

    auto& surf_reg = gfx::HostSurfaceRegistry::instance();
    const uint64_t sid = surf_reg.create_child_surface(
        width,
        height,
        gfx::ChildSurfaceKind::ImageReaderConsumer,
        reader_id,
        &on_child_surface_rgba_trampoline,
        nullptr);
    if (sid == 0) {
        if (error) *error = "Failed to create backing Surface for ImageReader";
        return 0;
    }
    surf_reg.set_child_surface_format(sid, hal_format, dataspace, state->logical_usage);
    state->surface_id = sid;

    {
        std::lock_guard<std::mutex> lock(registry_mu_);
        readers_by_id_.emplace(reader_id, state);
        readers_by_surface_.emplace(sid, std::move(state));
    }
    return reader_id;
}

std::shared_ptr<ImageReaderRegistry::ReaderState> ImageReaderRegistry::find_reader(
    uint64_t reader_id) const {
    if (reader_id == 0) return nullptr;
    std::lock_guard<std::mutex> lock(registry_mu_);
    auto it = readers_by_id_.find(reader_id);
    return it != readers_by_id_.end() ? it->second : nullptr;
}

std::shared_ptr<ImageReaderRegistry::ReaderState> ImageReaderRegistry::find_reader_by_surface(
    uint64_t surface_id) const {
    if (surface_id == 0) return nullptr;
    std::lock_guard<std::mutex> lock(registry_mu_);
    auto it = readers_by_surface_.find(surface_id);
    return it != readers_by_surface_.end() ? it->second : nullptr;
}

uint64_t ImageReaderRegistry::surface_id_for_reader(uint64_t reader_id) const {
    auto r = find_reader(reader_id);
    return r ? r->surface_id : 0;
}

bool ImageReaderRegistry::is_reader_surface(uint64_t surface_id) const {
    return find_reader_by_surface(surface_id) != nullptr;
}

bool ImageReaderRegistry::reader_format_for_surface(uint64_t surface_id,
                                                    int32_t* out_hal_format,
                                                    int32_t* out_width,
                                                    int32_t* out_height) const {
    auto r = find_reader_by_surface(surface_id);
    if (!r) return false;
    if (out_hal_format) *out_hal_format = r->hal_format;
    if (out_width) *out_width = r->width;
    if (out_height) *out_height = r->height;
    return true;
}

gfx::ahb::Buffer* ImageReaderRegistry::acquire_or_allocate_buffer(ReaderState& reader,
                                                                  int32_t ahb_format,
                                                                  int32_t ahb_w,
                                                                  int32_t ahb_h,
                                                                  uint64_t ahb_usage) {
    {
        std::lock_guard<std::mutex> lock(reader.mu);
        for (auto it = reader.free_pool.begin(); it != reader.free_pool.end(); ++it) {
            gfx::ahb::Buffer* candidate = *it;
            gfx::ahb::Desc desc{};
            gfx::ahb::describe(candidate, &desc);
            if (static_cast<int32_t>(desc.format) == ahb_format &&
                static_cast<int32_t>(desc.width) == ahb_w &&
                static_cast<int32_t>(desc.height) == ahb_h &&
                desc.usage == ahb_usage &&
                gfx::ahb::is_uniquely_owned(candidate)) {
                reader.free_pool.erase(it);
                return candidate;
            }
        }
    }
    gfx::ahb::Desc desc{};
    desc.width = static_cast<uint32_t>(ahb_w);
    desc.height = static_cast<uint32_t>(ahb_h);
    desc.layers = 1u;
    desc.format = static_cast<uint32_t>(ahb_format);
    desc.usage = ahb_usage;
    gfx::ahb::Buffer* buf = nullptr;
    if (gfx::ahb::allocate(&desc, &buf) != 0) {
        return nullptr;
    }
    return buf;
}

bool ImageReaderRegistry::commit_slot(const std::shared_ptr<ReaderState>& reader,
                                      std::shared_ptr<ImageSlot> slot,
                                      bool allow_drop_oldest) {
    std::shared_ptr<NotificationHandle> handle;
    std::shared_ptr<ImageSlot> dropped;
    {
        std::lock_guard<std::mutex> lock(reader->mu);
        if (reader->closed) return false;
        const size_t max_pending = static_cast<size_t>(std::max(reader->max_images + 2, 3));
        if (reader->pending.size() >= max_pending) {
            if (!allow_drop_oldest) {
                return false;
            }
            dropped = std::move(reader->pending.front());
            reader->pending.pop_front();
        }
        reader->pending.push_back(std::move(slot));
        handle = reader->notify_handle;
    }
    // Recycle dropped pending buffer outside the push if reusable.
    if (dropped && dropped->buffer && gfx::ahb::is_uniquely_owned(dropped->buffer)) {
        std::lock_guard<std::mutex> lock(reader->mu);
        if (!reader->closed &&
            reader->free_pool.size() < static_cast<size_t>(reader->max_images + 2)) {
            reader->free_pool.push_back(dropped->buffer);
            dropped->buffer = nullptr;
        }
    }
    // Dispatch ImageReader.postEventFromNative asynchronously on the dedicated
    // notification thread so HWUI frame callbacks never acquire ImageReader.mCloseLock.
    if (handle && !handle->closed.load(std::memory_order_acquire)) {
        enqueue_notification(std::move(handle), false);
    }
    return true;
}

bool ImageReaderRegistry::enqueue_nv12(uint64_t surface_id,
                                       const uint8_t* y_plane,
                                       size_t y_stride,
                                       const uint8_t* uv_interleaved,
                                       size_t uv_stride,
                                       int32_t width,
                                       int32_t height,
                                       int64_t timestamp_ns,
                                       bool allow_drop_oldest) {
    if (!y_plane || !uv_interleaved || width <= 0 || height <= 0 ||
        (width & 1) != 0 || (height & 1) != 0) {
        return false;
    }
    auto reader = find_reader_by_surface(surface_id);
    if (!reader || reader->hal_format != kHalYuv420888) return false;

    const uint64_t ahb_usage = sanitize_ahb_usage(kHalYuv420888, reader->logical_usage);
    gfx::ahb::Buffer* buf =
        acquire_or_allocate_buffer(*reader, kHalYuv420888, width, height, ahb_usage);
    if (!buf) return false;

    gfx::ahb::Planes planes{};
    if (gfx::ahb::lock_planes(buf, kUsageCpuWriteOften, -1, nullptr, &planes) != 0 ||
        planes.planeCount < 3) {
        gfx::ahb::release(buf);
        return false;
    }
    auto* dst_y = static_cast<uint8_t*>(planes.planes[0].data);
    const size_t dst_y_stride = planes.planes[0].rowStride;
    for (int32_t row = 0; row < height; ++row) {
        std::memcpy(dst_y + static_cast<size_t>(row) * dst_y_stride,
                    y_plane + static_cast<size_t>(row) * y_stride,
                    static_cast<size_t>(width));
    }
    auto* dst_uv = static_cast<uint8_t*>(planes.planes[1].data);
    const size_t dst_uv_stride = planes.planes[1].rowStride;
    for (int32_t row = 0; row < height / 2; ++row) {
        std::memcpy(dst_uv + static_cast<size_t>(row) * dst_uv_stride,
                    uv_interleaved + static_cast<size_t>(row) * uv_stride,
                    static_cast<size_t>(width));
    }
    gfx::ahb::unlock(buf, nullptr);

    auto slot = std::make_shared<ImageSlot>();
    slot->reader_id = reader->id;
    slot->buffer = buf;
    slot->timestamp_ns = timestamp_ns;
    slot->width = width;
    slot->height = height;
    slot->hal_format = kHalYuv420888;
    slot->dataspace = reader->dataspace;
    slot->payload_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 3u / 2u;
    return commit_slot(reader, std::move(slot), allow_drop_oldest);
}

bool ImageReaderRegistry::enqueue_rgba(uint64_t surface_id,
                                       const uint8_t* rgba,
                                       int32_t width,
                                       int32_t height,
                                       int32_t stride_bytes,
                                       int64_t timestamp_ns,
                                       bool allow_drop_oldest) {
    if (!rgba || width <= 0 || height <= 0 || stride_bytes < width * 4) return false;
    auto reader = find_reader_by_surface(surface_id);
    if (!reader) return false;

    if (reader->hal_format == kHalYuv420888) {
        const int32_t w = width & ~1;
        const int32_t h = height & ~1;
        if (w <= 0 || h <= 0) return false;
        const uint64_t ahb_usage = sanitize_ahb_usage(kHalYuv420888, reader->logical_usage);
        gfx::ahb::Buffer* buf =
            acquire_or_allocate_buffer(*reader, kHalYuv420888, w, h, ahb_usage);
        if (!buf) return false;
        gfx::ahb::Planes planes{};
        if (gfx::ahb::lock_planes(buf, kUsageCpuWriteOften, -1, nullptr, &planes) != 0 ||
            planes.planeCount < 3) {
            gfx::ahb::release(buf);
            return false;
        }
        rgba_to_nv12(rgba, stride_bytes, w, h,
                     static_cast<uint8_t*>(planes.planes[0].data),
                     static_cast<int32_t>(planes.planes[0].rowStride),
                     static_cast<uint8_t*>(planes.planes[1].data),
                     static_cast<int32_t>(planes.planes[1].rowStride));
        gfx::ahb::unlock(buf, nullptr);

        auto slot = std::make_shared<ImageSlot>();
        slot->reader_id = reader->id;
        slot->buffer = buf;
        slot->timestamp_ns = timestamp_ns;
        slot->width = w;
        slot->height = h;
        slot->hal_format = kHalYuv420888;
        slot->dataspace = reader->dataspace;
        slot->payload_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 3u / 2u;
        return commit_slot(reader, std::move(slot), allow_drop_oldest);
    }

    if (reader->hal_format != kHalRgba8888 &&
        reader->hal_format != kHalRgbx8888 &&
        reader->hal_format != kHalPrivate) {
        return false;
    }

    const int32_t ahb_fmt = kHalRgba8888;
    const uint64_t ahb_usage = sanitize_ahb_usage(ahb_fmt, reader->logical_usage);
    gfx::ahb::Buffer* buf =
        acquire_or_allocate_buffer(*reader, ahb_fmt, width, height, ahb_usage);
    if (!buf) return false;

    void* dst_ptr = nullptr;
    int32_t pixel_stride = 0;
    int32_t row_stride = 0;
    if (gfx::ahb::lock_info(buf, kUsageCpuWriteOften, -1, nullptr,
                            &dst_ptr, &pixel_stride, &row_stride) != 0 || !dst_ptr) {
        gfx::ahb::release(buf);
        return false;
    }
    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    for (int32_t y = 0; y < height; ++y) {
        std::memcpy(static_cast<uint8_t*>(dst_ptr) + static_cast<size_t>(y) * static_cast<size_t>(row_stride),
                    rgba + static_cast<size_t>(y) * static_cast<size_t>(stride_bytes),
                    row_bytes);
    }
    gfx::ahb::unlock(buf, nullptr);

    auto slot = std::make_shared<ImageSlot>();
    slot->reader_id = reader->id;
    slot->buffer = buf;
    slot->timestamp_ns = timestamp_ns;
    slot->width = width;
    slot->height = height;
    slot->hal_format = reader->hal_format;
    slot->dataspace = reader->dataspace;
    slot->payload_bytes = row_bytes * static_cast<size_t>(height);
    return commit_slot(reader, std::move(slot), allow_drop_oldest);
}

bool ImageReaderRegistry::enqueue_jpeg(uint64_t surface_id,
                                       const uint8_t* jpeg_bytes,
                                       size_t jpeg_len,
                                       int32_t width,
                                       int32_t height,
                                       int64_t timestamp_ns) {
    if (!jpeg_bytes || jpeg_len == 0 || jpeg_len > kMaxBlobBytes || width <= 0 || height <= 0) {
        return false;
    }
    auto reader = find_reader_by_surface(surface_id);
    if (!reader || reader->hal_format != kHalBlob ||
        !is_supported_blob_dataspace(reader->dataspace)) {
        return false;
    }

    const uint64_t ahb_usage = sanitize_ahb_usage(kHalBlob, reader->logical_usage);
    gfx::ahb::Desc desc{};
    desc.width = static_cast<uint32_t>(jpeg_len);
    desc.height = 1u;
    desc.layers = 1u;
    desc.format = static_cast<uint32_t>(kHalBlob);
    desc.usage = ahb_usage;
    gfx::ahb::Buffer* buf = nullptr;
    if (gfx::ahb::allocate(&desc, &buf) != 0 || !buf) {
        return false;
    }
    void* dst = nullptr;
    if (gfx::ahb::lock(buf, kUsageCpuWriteOften, -1, nullptr, &dst) != 0 || !dst) {
        gfx::ahb::release(buf);
        return false;
    }
    std::memcpy(dst, jpeg_bytes, jpeg_len);
    gfx::ahb::unlock(buf, nullptr);

    auto slot = std::make_shared<ImageSlot>();
    slot->reader_id = reader->id;
    slot->buffer = buf;
    slot->timestamp_ns = timestamp_ns;
    slot->width = width;
    slot->height = height;
    slot->hal_format = kHalBlob;
    slot->dataspace = reader->dataspace;
    slot->payload_bytes = jpeg_len;
    // Never silently drop still JPEG frames.
    return commit_slot(reader, std::move(slot), false);
}

int32_t ImageReaderRegistry::acquire_next(uint64_t reader_id,
                                          std::shared_ptr<ImageSlot>* out_slot) {
    auto reader = find_reader(reader_id);
    if (!reader) return kAcquireNoBufs;

    std::shared_ptr<ImageSlot> slot;
    {
        std::lock_guard<std::mutex> lock(reader->mu);
        if (reader->closed) return kAcquireNoBufs;
        // Check maxImages limit BEFORE popping pending queue per Android contract.
        if (static_cast<int32_t>(reader->acquired.size()) >= reader->max_images) {
            return kAcquireMaxImages;
        }
        if (reader->pending.empty()) {
            return kAcquireNoBufs;
        }
        slot = std::move(reader->pending.front());
        reader->pending.pop_front();
    }

    uint64_t slot_id = 0;
    {
        std::lock_guard<std::mutex> lock(registry_mu_);
        slot_id = next_slot_id_++;
        slot->slot_id = slot_id;
        active_slots_.emplace(slot_id, slot);
    }
    {
        std::lock_guard<std::mutex> lock(reader->mu);
        if (reader->closed) {
            std::lock_guard<std::mutex> rlock(registry_mu_);
            active_slots_.erase(slot_id);
            return kAcquireNoBufs;
        }
        reader->acquired.emplace(slot_id, slot);
    }
    if (out_slot) *out_slot = std::move(slot);
    return kAcquireSuccess;
}

std::shared_ptr<ImageSlot> ImageReaderRegistry::find_acquired_slot(uint64_t slot_id) const {
    if (slot_id == 0) return nullptr;
    std::lock_guard<std::mutex> lock(registry_mu_);
    auto it = active_slots_.find(slot_id);
    return it != active_slots_.end() ? it->second : nullptr;
}

bool ImageReaderRegistry::lock_slot_planes(uint64_t slot_id,
                                           std::vector<ImagePlaneView>* out_planes) {
    if (!out_planes) return false;
    out_planes->clear();
    auto slot = find_acquired_slot(slot_id);
    if (!slot) return false;
    auto reader = find_reader(slot->reader_id);
    if (!reader) return false;

    std::lock_guard<std::mutex> lock(reader->mu);
    if (reader->closed || reader->acquired.find(slot_id) == reader->acquired.end() ||
        !slot->buffer) {
        return false;
    }
    if (slot->hal_format == kHalPrivate) {
        return true;  // 0 planes for ImageFormat.PRIVATE.
    }

    gfx::ahb::Planes planes{};
    if (!slot->planes_locked) {
        if (gfx::ahb::lock_planes(slot->buffer, kUsageCpuReadOften, -1, nullptr, &planes) != 0) {
            return false;
        }
        slot->planes_locked = true;
    } else {
        // Already locked for reading; query plane geometry via lock_planes (multiple readers ok)
        // and immediately balance the extra reader count.
        if (gfx::ahb::lock_planes(slot->buffer, kUsageCpuReadOften, -1, nullptr, &planes) != 0) {
            return false;
        }
        gfx::ahb::unlock(slot->buffer, nullptr);
    }

    if (slot->hal_format == kHalYuv420888) {
        if (planes.planeCount < 3) return false;
        const size_t y_len =
            static_cast<size_t>(slot->height - 1) * planes.planes[0].rowStride +
            static_cast<size_t>(slot->width - 1) * planes.planes[0].pixelStride + 1u;
        const int32_t chroma_w = slot->width / 2;
        const int32_t chroma_h = slot->height / 2;
        const size_t uv_len =
            static_cast<size_t>(chroma_h - 1) * planes.planes[1].rowStride +
            static_cast<size_t>(chroma_w - 1) * planes.planes[1].pixelStride + 1u;
        out_planes->push_back({planes.planes[0].data, y_len,
                               static_cast<int32_t>(planes.planes[0].rowStride),
                               static_cast<int32_t>(planes.planes[0].pixelStride)});
        out_planes->push_back({planes.planes[1].data, uv_len,
                               static_cast<int32_t>(planes.planes[1].rowStride),
                               static_cast<int32_t>(planes.planes[1].pixelStride)});
        out_planes->push_back({planes.planes[2].data, uv_len,
                               static_cast<int32_t>(planes.planes[2].rowStride),
                               static_cast<int32_t>(planes.planes[2].pixelStride)});
        return true;
    }

    if (slot->hal_format == kHalBlob) {
        if (planes.planeCount < 1) return false;
        out_planes->push_back({planes.planes[0].data, slot->payload_bytes, 0, 0});
        return true;
    }

    // RGBA_8888 / RGBX_8888
    if (planes.planeCount < 1) return false;
    const size_t len =
        static_cast<size_t>(slot->height - 1) * planes.planes[0].rowStride +
        static_cast<size_t>(slot->width - 1) * planes.planes[0].pixelStride +
        planes.planes[0].pixelStride;
    out_planes->push_back({planes.planes[0].data, len,
                           static_cast<int32_t>(planes.planes[0].rowStride),
                           static_cast<int32_t>(planes.planes[0].pixelStride)});
    return true;
}

gfx::ahb::Buffer* ImageReaderRegistry::retain_slot_hardware_buffer(uint64_t slot_id) {
    auto slot = find_acquired_slot(slot_id);
    if (!slot) return nullptr;
    auto reader = find_reader(slot->reader_id);
    if (!reader) return nullptr;
    std::lock_guard<std::mutex> lock(reader->mu);
    if (reader->closed || reader->acquired.find(slot_id) == reader->acquired.end() ||
        !slot->buffer) {
        return nullptr;
    }
    gfx::ahb::acquire(slot->buffer);
    return slot->buffer;
}

void ImageReaderRegistry::release_image(uint64_t reader_id, uint64_t slot_id) {
    if (slot_id == 0) return;
    std::shared_ptr<ImageSlot> slot;
    {
        std::lock_guard<std::mutex> lock(registry_mu_);
        auto it = active_slots_.find(slot_id);
        if (it != active_slots_.end()) {
            slot = std::move(it->second);
            active_slots_.erase(it);
        }
    }
    auto reader = find_reader(reader_id);
    if (!reader) return;
    std::lock_guard<std::mutex> lock(reader->mu);
    auto ait = reader->acquired.find(slot_id);
    if (ait != reader->acquired.end()) {
        if (!slot) slot = std::move(ait->second);
        reader->acquired.erase(ait);
    }
    if (slot && slot->buffer) {
        if (slot->planes_locked) {
            gfx::ahb::unlock(slot->buffer, nullptr);
            slot->planes_locked = false;
        }
        // Only recycle into free pool if no external HardwareBuffer retains a reference.
        if (!reader->closed && slot->hal_format != kHalBlob &&
            gfx::ahb::is_uniquely_owned(slot->buffer) &&
            reader->free_pool.size() < static_cast<size_t>(reader->max_images + 2)) {
            reader->free_pool.push_back(slot->buffer);
            slot->buffer = nullptr;
        }
    }
}

void ImageReaderRegistry::discard_free_buffers(uint64_t reader_id) {
    auto reader = find_reader(reader_id);
    if (!reader) return;
    std::vector<gfx::ahb::Buffer*> to_release;
    {
        std::lock_guard<std::mutex> lock(reader->mu);
        to_release.swap(reader->free_pool);
    }
    for (auto* b : to_release) {
        gfx::ahb::release(b);
    }
}

void ImageReaderRegistry::close_reader(uint64_t reader_id) {
    std::shared_ptr<ReaderState> reader;
    {
        std::lock_guard<std::mutex> lock(registry_mu_);
        auto it = readers_by_id_.find(reader_id);
        if (it == readers_by_id_.end()) return;
        reader = std::move(it->second);
        readers_by_id_.erase(it);
        if (reader) {
            readers_by_surface_.erase(reader->surface_id);
        }
    }
    if (!reader) return;

    uint64_t sid = 0;
    std::shared_ptr<NotificationHandle> handle;
    std::vector<uint64_t> stale_slot_ids;
    std::vector<gfx::ahb::Buffer*> free_buffers;
    std::deque<std::shared_ptr<ImageSlot>> pending_slots;
    {
        std::lock_guard<std::mutex> lock(reader->mu);
        reader->closed = true;
        sid = reader->surface_id;
        handle = std::move(reader->notify_handle);
        if (handle) {
            handle->closed.store(true, std::memory_order_release);
        }
        pending_slots.swap(reader->pending);
        free_buffers.swap(reader->free_pool);
        for (const auto& [slot_id, _] : reader->acquired) {
            stale_slot_ids.push_back(slot_id);
        }
        reader->acquired.clear();
    }
    if (!stale_slot_ids.empty()) {
        std::lock_guard<std::mutex> lock(registry_mu_);
        for (uint64_t id : stale_slot_ids) {
            active_slots_.erase(id);
        }
    }
    // Destroy child surface outside any locks; HWUI frame trampoline never calls
    // back into Java synchronously so detachAndAbandon() cannot deadlock mCloseLock.
    if (sid != 0) {
        gfx::HostSurfaceRegistry::instance().destroy_child_surface(sid);
    }
    for (auto* b : free_buffers) {
        gfx::ahb::release(b);
    }
    pending_slots.clear();
    // Serialize global ref deletion on the notification thread so in-flight
    // postEventFromNative() calls never race DeleteGlobalRef().
    if (handle) {
        enqueue_notification(std::move(handle), true);
    }
}

void ImageReaderRegistry::shutdown() {
    std::vector<uint64_t> ids;
    {
        std::lock_guard<std::mutex> lock(registry_mu_);
        for (const auto& [id, _] : readers_by_id_) {
            ids.push_back(id);
        }
    }
    for (uint64_t id : ids) {
        close_reader(id);
    }

    // Drain all pending notifications / global-ref releases and stop the dispatcher
    // thread BEFORE shutdown_image_reader_jni() deletes g_ir_jni.reader_cls.
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(notify_mu_);
        notify_stop_ = true;
        notify_cv_.notify_all();
        to_join = std::move(notify_thread_);
    }
    if (to_join.joinable()) {
        to_join.join();
    }

    std::lock_guard<std::mutex> lock(registry_mu_);
    active_slots_.clear();
    post_event_fn_ = nullptr;
    release_ref_fn_ = nullptr;
    detach_thread_fn_ = nullptr;
}

}  // namespace artlet::runtime::art::media
