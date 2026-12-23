// Copyright (C) 2017 The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0

// Host port of frameworks/native/libs/nativewindow/AHardwareBuffer.cpp.
// Preserve the NDK layout, usage rules, plane order and fence contract.
// The host allocator replaces GraphicBufferMapper and the device gralloc HAL.
#include "graphics/hardware_buffer.hpp"
#include "graphics/gl_pixel_unpack.hpp"
#include "graphics/host_egl.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <new>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::gfx::ahb {
namespace {

constexpr uint32_t kRgba = 1, kRgbx = 2, kRgb = 3, kRgb565 = 4, kRgba16f = 0x16;
constexpr uint32_t kBlob = 0x21, kYuv420 = 0x23, kRgb10a2 = 0x2b, kP010 = 0x36, kR8 = 0x38;
constexpr uint64_t kRead = 0xf, kWrite = 0xf0, kSampled = 0x100;
constexpr uint64_t kFramebuffer = 0x200, kOverlay = 0x800;
constexpr uint64_t kGpu = kSampled | kFramebuffer;
constexpr uint64_t kMaxBytes = 512ull << 20;

struct Layout {
    uint32_t pixel, row;
    size_t bytes;
    bool yuv;
};

bool cpu_usage(uint64_t u) {
    const auto read = u & kRead, write = u & kWrite;
    return (!read || read == 2 || read == 3) && (!write || write == 0x20 || write == 0x30);
}

// The same predicate is used for the query, allocation and handle import.
// Never claim protected or vendor-specific allocation support.
bool layout(const Desc& d, Layout& out) {
    if (!d.width || !d.height || d.layers != 1 || d.rfu0 || d.rfu1 ||
        !cpu_usage(d.usage) || (d.usage & ~(kRead | kWrite | kGpu | kOverlay))) return false;
    if ((d.usage & kOverlay) && d.format == kBlob) return false;
    if ((d.usage & kGpu) && d.format != kRgba) return false;
    const bool yuv = d.format == kYuv420 || d.format == kP010;
    if (yuv && ((d.width | d.height) & 1)) return false;
    uint32_t pixel;
    switch (d.format) {
        case kBlob:
            if (d.height != 1) return false;
            pixel = 1;
            break;
        case kYuv420: case kR8: pixel = 1; break;
        case kP010: case kRgb565: pixel = 2; break;
        case kRgb: pixel = 3; break;
        case kRgba: case kRgbx: case kRgb10a2: pixel = 4; break;
        case kRgba16f: pixel = 8; break;
        default: return false;
    }
    const uint64_t row = uint64_t(d.width) * pixel;
    if (row > kMaxBytes) return false;
    const uint64_t bytes = row * (d.height + (yuv ? uint64_t(d.height) / 2 : 0));
    if (bytes > kMaxBytes) return false;
    out = {pixel, uint32_t(row), size_t(bytes), yuv};
    return true;
}

int backing_fd(size_t bytes) {
#ifdef __APPLE__
    char path[] = "/tmp/artlet-ahb-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    if (unlink(path) != 0) {
        close(fd);
        return -1;
    }
    bool ok = fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && ftruncate(fd, bytes) == 0;
#else
    int fd = memfd_create("artlet-ahb", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    bool ok = ftruncate(fd, bytes) == 0 &&
              fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) == 0;
#endif
    if (ok) return fd;
    close(fd);
    return -1;
}

// native_handle_t followed by one owned file descriptor.
struct NativeHandle {
    int version, numFds, numInts, fd;
};

// Parcel and SCM_RIGHTS may return another fd for the same allocation.
// Key on the validated file identity, never on a caller-provided buffer id.
using FileKey = std::pair<dev_t, ino_t>;
std::mutex imports_mu;
std::map<FileKey, Buffer*> imports;

uint64_t next_id() {
    static std::atomic<uint32_t> next{1};
    return (uint64_t(getpid()) << 32) | next.fetch_add(1);
}

}  // namespace

struct Buffer {
    std::atomic<uint32_t> refs{1};
    NativeHandle handle{int(offsetof(NativeHandle, fd)), 0, 0, -1};
    Desc desc;
    Layout layout;
    uint64_t id;
    mutable void* pixels = nullptr;
    mutable std::mutex mu;
    unsigned readers = 0;
    bool writing = false;
    FileKey file{};
    // The optional producer sibling belongs to a separate guest EGL display.
    // Retain it through the lifetime of the corresponding HWUI image.
    mutable std::shared_ptr<void> producer_image;
    mutable std::shared_ptr<void> image;
    mutable AcquireWait acquire_wait;

    AcquireResult wait_locked(bool gpu) const {
        if (!acquire_wait) return AcquireResult::Ready;
        auto result = acquire_wait(gpu);
        // A server wait orders only the current queue. Other contexts and CPU
        // snapshots may still need the original fence.
        if (result == AcquireResult::Ready) acquire_wait = {};
        return result;
    }

    bool transfer(bool upload) const {
        auto& local = producer_image ? producer_image : image;
        return HostEglLayer::instance().transfer_buffer(local, desc.width, desc.height, pixels, upload);
    }

    bool download() const {
        if (wait_locked(false) == AcquireResult::Failed) return false;
        // Only internal GPU snapshots can arrive without a CPU mapping.
        // Allocate one on demand if a software canvas needs to read the layer.
        if (!pixels) {
            auto* mapping = mmap(nullptr, layout.bytes, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (mapping == MAP_FAILED) return false;
            pixels = mapping;
        }
        return !(desc.usage & kFramebuffer) || !image || transfer(false);
    }

    ~Buffer() {
        if (pixels) munmap(pixels, layout.bytes);
        if (handle.fd >= 0) close(handle.fd);
    }
};

int supported(const Desc* desc) {
    Layout l;
    return desc && layout(*desc, l);
}

int import_fd(int fd, const Desc& desc, uint64_t id, Buffer** out) {
    if (fd < 0) return -EINVAL;
    Layout l;
    struct stat st{};
    // An IPC handle must identify an anonymous allocation, never a named
    // file. Linux peers also guarantee it can't shrink after validation.
    if (!out || !id || !layout(desc, l) || desc.stride != desc.width ||
        fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 0 || st.st_size != off_t(l.bytes)) {
        close(fd);
        return -EINVAL;
    }
#if defined(__linux__)
    const int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || !(seals & F_SEAL_SHRINK)) {
        close(fd);
        return -EINVAL;
    }
#endif
    const FileKey key{st.st_dev, st.st_ino};
    std::unique_lock registry(imports_mu, std::defer_lock);
    if (desc.usage & kGpu) {
        registry.lock();
        auto it = imports.find(key);
        if (it != imports.end()) {
            close(fd);
            auto* b = it->second;
            if (b->id != id || std::memcmp(&desc, &b->desc, sizeof(desc))) return -EINVAL;
            acquire(b);
            *out = b;
            return 0;
        }
    }
    void* mapping = mmap(nullptr, l.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        close(fd);
        return -ENOMEM;
    }
    auto* b = new (std::nothrow) Buffer;
    if (!b) {
        munmap(mapping, l.bytes);
        close(fd);
        return -ENOMEM;
    }
    b->handle = {int(offsetof(NativeHandle, fd)), 1, 0, fd};
    b->desc = desc;
    b->layout = l;
    b->id = id;
    b->pixels = mapping;
    b->file = key;
    if (registry.owns_lock()) imports.emplace(key, b);
    *out = b;
    return 0;
}

int allocate(const Desc* desc, Buffer** out) {
    Layout l;
    if (!desc || !out || !layout(*desc, l)) return -EINVAL;
    const int fd = backing_fd(l.bytes);
    if (fd < 0) return -ENOMEM;
    Desc actual = *desc;
    actual.stride = actual.width;
    return import_fd(fd, actual, next_id(), out);
}

Buffer* import_image(const ExternalImage& source) {
    return adopt_image(source.width, source.height,
                       HostEglLayer::instance().import_buffer_image(source));
}

Buffer* adopt_image(uint32_t width, uint32_t height, std::shared_ptr<void> image,
                    std::shared_ptr<void> producer_image) {
    if (!image) return nullptr;
    Desc desc{width, height, 1, kRgba, kSampled | kFramebuffer, width, 0, 0};
    Layout l;
    if (!layout(desc, l)) return nullptr;
    auto* b = new (std::nothrow) Buffer;
    if (!b) return nullptr;
    b->desc = desc;
    b->layout = l;
    b->id = next_id();
    b->producer_image = std::move(producer_image);
    b->image = std::move(image);
    return b;
}

void set_acquire_wait(Buffer* b, AcquireWait wait) {
    b->acquire_wait = std::move(wait);
}

bool has_acquire_wait(const Buffer* b) {
    std::lock_guard guard(b->mu);
    return static_cast<bool>(b->acquire_wait);
}

bool has_gpu_image(const Buffer* b) {
    if (!b) return false;
    std::lock_guard guard(b->mu);
    return b->image != nullptr;
}

void* gpu_image(const Buffer* b) {
    if (!b) return nullptr;
    std::lock_guard guard(b->mu);
    return b->wait_locked(false) == AcquireResult::Ready ? b->image.get() : nullptr;
}

void* pending_image(const Buffer* b) {
    if (!b) return nullptr;
    std::lock_guard guard(b->mu);
    return b->image.get();
}

AcquireResult acquire_image(const Buffer* b, bool gpu) {
    if (!b) return AcquireResult::Failed;
    std::lock_guard guard(b->mu);
    return b->wait_locked(gpu);
}

void acquire(Buffer* b) {
    if (b) b->refs.fetch_add(1, std::memory_order_relaxed);
}

void release(Buffer* b) {
    if (!b) return;
    std::unique_lock registry(imports_mu, std::defer_lock);
    if ((b->desc.usage & kGpu) && b->handle.fd >= 0) registry.lock();
    if (b->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (registry.owns_lock()) {
        imports.erase(b->file);
        registry.unlock();
    }
    delete b;
}

bool is_uniquely_owned(const Buffer* b) {
    return b && b->refs.load(std::memory_order_acquire) == 1;
}

void describe(const Buffer* b, Desc* out) {
    if (b && out) *out = b->desc;
}

int get_id(const Buffer* b, uint64_t* out) {
    if (!b || !out) return -EINVAL;
    *out = b->id;
    return 0;
}

size_t size(const Buffer* b) { return b ? b->layout.bytes : 0; }
const void* native_handle(const Buffer* b) { return b && b->handle.fd >= 0 ? &b->handle : nullptr; }
int duplicate_fd(const Buffer* b) {
    return native_handle(b) && compositor_pixels(b) ? fcntl(b->handle.fd, F_DUPFD_CLOEXEC, 0) : -1;
}

int lock(Buffer* b, uint64_t usage, int32_t fence, const Rect* rect, void** addr) {
    if (!b || !addr || !usage || !cpu_usage(usage) || (usage & ~(kRead | kWrite))) return -EINVAL;
    const auto& d = b->desc;
    if (((usage & kRead) && !(d.usage & kRead)) || ((usage & kWrite) && !(d.usage & kWrite)))
        return -EINVAL;
    if (rect && (rect->left < 0 || rect->top < 0 || rect->right <= rect->left ||
                 rect->bottom <= rect->top || uint32_t(rect->right) > d.width ||
                 uint32_t(rect->bottom) > d.height)) return -EINVAL;
    if (fence >= 0) {
        pollfd p{fence, POLLIN, 0};
        int result;
        do { result = poll(&p, 1, -1); } while (result < 0 && errno == EINTR);
        close(fence);
        if (result < 0 || !(p.revents & POLLIN) || (p.revents & (POLLERR | POLLNVAL))) return -EINVAL;
    }
    std::lock_guard guard(b->mu);
    // BLOB permits concurrent access. Other formats allow multiple readers.
    if (d.format != kBlob && (b->writing || (b->readers && (usage & kWrite)))) return -EBUSY;
    if (!b->readers && ((usage & kRead) || rect) && !b->download()) return -EIO;
    if (d.format != kBlob && (usage & kWrite)) b->writing = true;
    else ++b->readers;
    *addr = b->pixels;
    return 0;
}

int lock_info(Buffer* b, uint64_t usage, int32_t fence, const Rect* rect, void** addr,
              int32_t* pixel, int32_t* row) {
    if (pixel) *pixel = -1;
    if (row) *row = -1;
    // Android INVALID_OPERATION. A multi-plane buffer has no single pixel stride.
    if (b && b->layout.yuv) return -38;
    int rc = lock(b, usage, fence, rect, addr);
    if (rc) return rc;
    if (pixel) *pixel = b->layout.pixel;
    if (row) *row = b->layout.row;
    return 0;
}

int lock_planes(Buffer* b, uint64_t usage, int32_t fence, const Rect* rect, Planes* out) {
    if (!out) return -EINVAL;
    *out = {};
    void* data;
    int rc = lock(b, usage, fence, rect, &data);
    if (rc) return rc;
    const auto& l = b->layout;
    out->planes[0] = {data, l.pixel, l.row};
    out->planeCount = 1;
    if (l.yuv) {
        // NDK plane order is always Y, Cb, Cr. NV12 and P010 interleave chroma.
        auto* uv = static_cast<uint8_t*>(data) + size_t(l.row) * b->desc.height;
        out->planes[1] = {uv, 2 * l.pixel, l.row};
        out->planes[2] = {uv + l.pixel, 2 * l.pixel, l.row};
        out->planeCount = 3;
    }
    return 0;
}

int unlock(Buffer* b, int32_t* fence) {
    if (!b) return -EINVAL;
    std::lock_guard guard(b->mu);
    if (!b->writing && !b->readers) return -EINVAL;
    if (fence) *fence = -1;
    if (b->writing) {
        b->writing = false;
        if (b->image && !b->transfer(true)) return -EIO;
    } else --b->readers;
    return 0;
}

bool can_image(const Buffer* b) { return b && (b->desc.usage & kGpu); }

const uint8_t* compositor_pixels(const Buffer* b) {
    if (!b) return nullptr;
    std::lock_guard guard(b->mu);
    if (b->writing || (!b->readers && !b->download())) return nullptr;
    return static_cast<const uint8_t*>(b->pixels);
}

// A gralloc handle is private to its allocator. Use a versioned Artlet
// payload, with one SCM_RIGHTS descriptor, never a process-local pointer.
struct WireHandle {
    uint32_t magic = 0x31424841;  // AHB1
    uint32_t reserved = 0;
    uint64_t id;
    Desc desc;
};
static_assert(sizeof(WireHandle) == 56);

int send_handle(const Buffer* b, int socket) {
    if (!b) return -EINVAL;
    if (!native_handle(b) || !compositor_pixels(b)) return -EIO;
    WireHandle wire{.id = b->id, .desc = b->desc};
    iovec iov{&wire, sizeof(wire)};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&msg);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &b->handle.fd, sizeof(int));
    ssize_t n;
    do { n = sendmsg(socket, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == sizeof(wire) ? 0 : -EIO;
}

int recv_handle(int socket, Buffer** out) {
    if (!out) return -EINVAL;
    *out = nullptr;
    WireHandle wire{};
    iovec iov{&wire, sizeof(wire)};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    int flags = MSG_WAITALL;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif
    ssize_t n;
    do { n = recvmsg(socket, &msg, flags); } while (n < 0 && errno == EINTR);
    if (n < 0) return -EIO;
    bool valid = n == sizeof(wire) && !(msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) &&
                 wire.magic == WireHandle{}.magic && !wire.reserved;
    int fd = -1;
    for (auto* h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h)) {
        if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
        for (size_t i = 0; CMSG_LEN(i + sizeof(int)) <= h->cmsg_len; i += sizeof(int)) {
            int next;
            memcpy(&next, CMSG_DATA(h) + i, sizeof(int));
            if (fd >= 0) {
                close(next);
                valid = false;
            } else fd = next;
        }
    }
    if (fd < 0) return -EINVAL;
    if (!valid || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        return -EINVAL;
    }
    return import_fd(fd, wire.desc, wire.id, out);
}

// Rebind the same physical storage for every EGLImage sibling. Only sampled
// buffers can fall back to an upload on hosts without image import.
bool bind_image(Buffer* b, uint32_t target, bool renderbuffer) {
    if (!can_image(b) || !HostEglLayer::instance().current_logical_context()) return false;
    std::lock_guard guard(b->mu);
    if (b->writing || b->readers) return false;
    const bool writable = (b->desc.usage & kFramebuffer) != 0;
    if (renderbuffer && (!writable || target != 0x8d41)) return false;
    if (!renderbuffer && target != kGlTexture2D && target != kGlTextureExternalOes) return false;
    if (target == kGlTextureExternalOes && !(b->desc.usage & kSampled)) return false;
#ifdef __APPLE__
    if (target == kGlTextureExternalOes && HostGlesDispatch::emulate_external_texture())
        target = kGlTexture2D;
#endif
    const auto& gl = HostGlesDispatch::instance().core();
    auto& egl = HostEglLayer::instance();
    if (!b->image && !b->transfer(true)) b->image.reset();
    if (b->image) {
        using Bind = void (*)(GLenum, void*);
        Bind fn = renderbuffer ? reinterpret_cast<Bind>(HostGlesDispatch::instance().resolve_proc(
                      "glEGLImageTargetRenderbufferStorageOES")) : gl.eglImageTargetTexture2DOES;
        if (!fn) return false;
        fn(target, b->image.get());
        return true;
    }
    if (writable || target != kGlTexture2D || !gl.getIntegerv || !gl.texImage2D || !gl.pixelStorei)
        return false;
    ScopedRgbaUnpack unpack(gl, egl.current_context_client_version());
    gl.texImage2D(kGlTexture2D, 0, kGlRgba, b->desc.width, b->desc.height, 0, kGlRgba,
                  kGlUnsignedByte, b->pixels);
    return true;
}

}  // namespace artlet::gfx::ahb
