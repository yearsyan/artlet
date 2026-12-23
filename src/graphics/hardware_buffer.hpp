#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include "graphics/gfx_export.hpp"

namespace artlet::gfx::ahb {

// LP64 android/hardware_buffer.h ABI shared by both guest CPUs. Keep the
// backing allocation in artlet_gfx so Java, EGL and the NDK share ownership.
struct Desc {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, rfu0;
    uint64_t rfu1;
};
struct Rect { int32_t left, top, right, bottom; };
struct Plane { void* data; uint32_t pixelStride, rowStride; };
struct Planes { uint32_t planeCount; Plane planes[4]; };
static_assert(sizeof(Desc) == 40 && offsetof(Desc, usage) == 16 && sizeof(Planes) == 72);

struct Buffer;
// A single-plane RGBA8 snapshot. The EGL import retains the native allocation
// independently of the producer's VkImage and VkDevice.
struct ExternalImage {
    uint32_t width = 0, height = 0;
    int fd = -1;
    uint32_t stride = 0, offset = 0;
    void* metal_texture = nullptr;
};
ARTLET_GFX_API Buffer* import_image(const ExternalImage&);
// Internal compositor snapshots own a physical EGLImage from the HWUI display.
Buffer* adopt_image(uint32_t width, uint32_t height, std::shared_ptr<void> image,
                    std::shared_ptr<void> producer_image = {});
// Set before publication. The first consumer waits for the producer copy.
// Dropped frames release the fence without waiting.
enum class AcquireResult { Failed, Ready, Queued };
using AcquireWait = std::function<AcquireResult(bool gpu)>;
void set_acquire_wait(Buffer*, AcquireWait);
// Use this pair only when the GPU consumer can enqueue a wait on its own context.
ARTLET_GFX_API void* pending_image(const Buffer*);
ARTLET_GFX_API AcquireResult acquire_image(const Buffer*, bool gpu = true);
bool has_gpu_image(const Buffer*);
bool has_acquire_wait(const Buffer*);
ARTLET_GFX_API void* gpu_image(const Buffer*);
ARTLET_GFX_API int supported(const Desc*);
ARTLET_GFX_API int allocate(const Desc*, Buffer**);
ARTLET_GFX_API void acquire(Buffer*);
ARTLET_GFX_API void release(Buffer*);
ARTLET_GFX_API bool is_uniquely_owned(const Buffer*);
ARTLET_GFX_API void describe(const Buffer*, Desc*);
ARTLET_GFX_API int get_id(const Buffer*, uint64_t*);
ARTLET_GFX_API const void* native_handle(const Buffer*);
ARTLET_GFX_API size_t size(const Buffer*);
ARTLET_GFX_API int lock(Buffer*, uint64_t, int32_t, const Rect*, void**);
ARTLET_GFX_API int lock_info(Buffer*, uint64_t, int32_t, const Rect*, void**, int32_t*, int32_t*);
ARTLET_GFX_API int lock_planes(Buffer*, uint64_t, int32_t, const Rect*, Planes*);
ARTLET_GFX_API int unlock(Buffer*, int32_t*);
ARTLET_GFX_API int send_handle(const Buffer*, int);
ARTLET_GFX_API int recv_handle(int, Buffer**);

// Artlet peers exchange the same descriptor over Unix sockets or Parcel.
ARTLET_GFX_API int duplicate_fd(const Buffer*);
ARTLET_GFX_API int import_fd(int owned_fd, const Desc&, uint64_t id, Buffer**);

bool can_image(const Buffer*);
ARTLET_GFX_API const uint8_t* compositor_pixels(const Buffer*);
bool bind_image(Buffer*, uint32_t target, bool renderbuffer);
#if defined(__APPLE__)
std::shared_ptr<void> signal_metal_queue(void* command_queue);
void* create_metal_image(void* display, void* (*create)(void*, void*, uint32_t, void*, const int32_t*),
                         int width, int height, const void* pixels);
#endif

}  // namespace artlet::gfx::ahb
