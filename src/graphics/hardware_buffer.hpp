#pragma once

#include <cstddef>
#include <cstdint>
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

// Only GPU-sampleable buffers may back an EGL_NATIVE_BUFFER_ANDROID image.
bool can_sample(const Buffer*);
const uint8_t* compositor_pixels(const Buffer*);
bool upload_texture(const Buffer*, uint32_t target);

}  // namespace artlet::gfx::ahb
