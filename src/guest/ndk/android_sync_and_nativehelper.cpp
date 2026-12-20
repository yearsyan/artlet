#include "guest/ndk/ndk_apis.hpp"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <sys/ioctl.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/sync_file.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace artlet::guest {
namespace {

// Exact Android NDK <linux/sync_file.h> ABI layouts (identical on Linux & Darwin LP64).
struct ArtletSyncFenceInfo {
    char obj_name[32];
    char driver_name[32];
    int32_t status;
    uint32_t flags;
    uint64_t timestamp_ns;
};

struct ArtletSyncFileInfo {
    char name[32];
    int32_t status;
    uint32_t flags;
    uint32_t num_fences;
    uint32_t pad;
    uint64_t sync_fence_info;
};

static_assert(sizeof(ArtletSyncFenceInfo) == 80);
static_assert(sizeof(ArtletSyncFileInfo) == 56);

uint64_t monotonic_now_ns() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

bool fd_is_open(int32_t fd) {
    return fd >= 0 && ::fcntl(fd, F_GETFD) >= 0;
}

extern "C" {

int32_t bionic_sync_merge(const char* name, int32_t fd1, int32_t fd2) {
    if (fd1 < 0 && fd2 < 0) {
        errno = EINVAL;
        return -1;
    }
#if defined(__linux__)
    if (fd1 >= 0 && fd2 >= 0) {
        struct sync_merge_data data {};
        data.fd2 = fd2;
        if (name && *name) {
            std::strncpy(data.name, name, sizeof(data.name) - 1);
        } else {
            std::strncpy(data.name, "artlet-sync", sizeof(data.name) - 1);
        }
        if (::ioctl(fd1, SYNC_IOC_MERGE, &data) == 0) {
            return data.fence;
        }
    }
#endif
    // Per Android <android/sync.h>, if either fence is invalid or already signaled
    // (or on non-sync_file virtual fds / macOS), behave like dup() of a valid fd.
    const int32_t valid = fd_is_open(fd1) ? fd1 : (fd_is_open(fd2) ? fd2 : -1);
    if (valid < 0) {
        errno = EBADF;
        return -1;
    }
    int duped = ::fcntl(valid, F_DUPFD_CLOEXEC, 3);
    return duped >= 0 ? static_cast<int32_t>(duped) : -1;
}

ArtletSyncFileInfo* bionic_sync_file_info(int32_t fd) {
    if (!fd_is_open(fd)) {
        errno = EBADF;
        return nullptr;
    }
#if defined(__linux__)
    {
        struct sync_file_info probe {};
        if (::ioctl(fd, SYNC_IOC_FILE_INFO, &probe) == 0) {
            auto* info = static_cast<ArtletSyncFileInfo*>(std::calloc(1, sizeof(ArtletSyncFileInfo)));
            if (!info) {
                errno = ENOMEM;
                return nullptr;
            }
            if (probe.num_fences > 0) {
                auto* fences = static_cast<ArtletSyncFenceInfo*>(
                    std::calloc(probe.num_fences, sizeof(ArtletSyncFenceInfo)));
                if (!fences) {
                    std::free(info);
                    errno = ENOMEM;
                    return nullptr;
                }
                struct sync_file_info full {};
                full.num_fences = probe.num_fences;
                full.sync_fence_info = static_cast<__u64>(reinterpret_cast<uintptr_t>(fences));
                if (::ioctl(fd, SYNC_IOC_FILE_INFO, &full) != 0) {
                    int saved = errno;
                    std::free(fences);
                    std::free(info);
                    errno = saved;
                    return nullptr;
                }
                std::memcpy(info, &full, sizeof(ArtletSyncFileInfo));
                return info;
            }
            std::memcpy(info, &probe, sizeof(ArtletSyncFileInfo));
            return info;
        }
    }
#endif
    // Fallback for virtual fence fds (pipe/eventfd) and macOS: report a valid signaled fence.
    auto* info = static_cast<ArtletSyncFileInfo*>(std::calloc(1, sizeof(ArtletSyncFileInfo)));
    auto* fence = static_cast<ArtletSyncFenceInfo*>(std::calloc(1, sizeof(ArtletSyncFenceInfo)));
    if (!info || !fence) {
        std::free(fence);
        std::free(info);
        errno = ENOMEM;
        return nullptr;
    }
    std::strncpy(info->name, "artlet-sync", sizeof(info->name) - 1);
    info->status = 1;  // signaled
    info->num_fences = 1;
    info->sync_fence_info = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fence));
    std::strncpy(fence->obj_name, "artlet", sizeof(fence->obj_name) - 1);
    std::strncpy(fence->driver_name, "artlet", sizeof(fence->driver_name) - 1);
    fence->status = 1;
    fence->timestamp_ns = monotonic_now_ns();
    return info;
}

void bionic_sync_file_info_free(ArtletSyncFileInfo* info) {
    if (!info) return;
    auto* fences = reinterpret_cast<void*>(static_cast<uintptr_t>(info->sync_fence_info));
    std::free(fences);
    std::free(info);
}

// ---- libnativehelper.so (AFileDescriptor_* + JNI_*JavaVM*) ----

struct FdJniCache {
    jclass fd_cls = nullptr;
    jmethodID fd_ctor = nullptr;
    jfieldID fd_field = nullptr;
};

std::mutex g_fd_jni_mu;
FdJniCache g_fd_jni;

bool ensure_fd_jni(JNIEnv* env, FdJniCache* out) {
    if (!env || !out) return false;
    std::lock_guard<std::mutex> lock(g_fd_jni_mu);
    if (!g_fd_jni.fd_cls) {
        jclass local = env->FindClass("java/io/FileDescriptor");
        if (!local || env->ExceptionCheck()) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            return false;
        }
        g_fd_jni.fd_cls = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
        if (!g_fd_jni.fd_cls) return false;
        g_fd_jni.fd_ctor = env->GetMethodID(g_fd_jni.fd_cls, "<init>", "()V");
        g_fd_jni.fd_field = env->GetFieldID(g_fd_jni.fd_cls, "descriptor", "I");
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    *out = g_fd_jni;
    return out->fd_cls && out->fd_ctor && out->fd_field;
}

jobject bionic_AFileDescriptor_create(JNIEnv* env) {
    FdJniCache ids;
    if (!ensure_fd_jni(env, &ids)) return nullptr;
    jobject obj = env->NewObject(ids.fd_cls, ids.fd_ctor);
    if (!obj || env->ExceptionCheck()) return nullptr;
    env->SetIntField(obj, ids.fd_field, -1);
    return obj;
}

int bionic_AFileDescriptor_getFd(JNIEnv* env, jobject fd_obj) {
    if (!env || !fd_obj) return -1;
    FdJniCache ids;
    if (!ensure_fd_jni(env, &ids)) return -1;
    if (!env->IsInstanceOf(fd_obj, ids.fd_cls)) return -1;
    return static_cast<int>(env->GetIntField(fd_obj, ids.fd_field));
}

void bionic_AFileDescriptor_setFd(JNIEnv* env, jobject fd_obj, int fd) {
    if (!env || !fd_obj) return;
    FdJniCache ids;
    if (!ensure_fd_jni(env, &ids)) return;
    if (!env->IsInstanceOf(fd_obj, ids.fd_cls)) return;
    env->SetIntField(fd_obj, ids.fd_field, static_cast<jint>(fd));
}

std::atomic<void* (*)(void*)> g_vm_wrapper{nullptr};
std::atomic<void*> g_fallback_host_vm{nullptr};

JavaVM* find_host_java_vm() {
    using GetVmsFn = jint (*)(JavaVM**, jsize, jsize*);
    auto* art_get_vms = reinterpret_cast<GetVmsFn>(::dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
    if (art_get_vms) {
        JavaVM* vm = nullptr;
        jsize count = 0;
        if (art_get_vms(&vm, 1, &count) == JNI_OK && count > 0 && vm) {
            return vm;
        }
    }
    return static_cast<JavaVM*>(g_fallback_host_vm.load(std::memory_order_acquire));
}

jint bionic_JNI_GetDefaultJavaVMInitArgs(void* vm_args) {
    if (!vm_args) return JNI_ERR;
    auto* args = static_cast<JavaVMInitArgs*>(vm_args);
    switch (args->version) {
        case JNI_VERSION_1_2:
        case JNI_VERSION_1_4:
        case JNI_VERSION_1_6:
            return JNI_OK;
        default:
            return JNI_EVERSION;
    }
}

jint bionic_JNI_CreateJavaVM(JavaVM**, void**, void*) {
    // ART already owns the process's single JavaVM instance.
    return JNI_EEXIST;
}

jint bionic_JNI_GetCreatedJavaVMs(JavaVM** vm_buf, jsize buf_len, jsize* n_vms) {
    if (!n_vms) return JNI_ERR;
    JavaVM* host_vm = find_host_java_vm();
    if (!host_vm) {
        *n_vms = 0;
        return JNI_OK;
    }
    void* out_vm = host_vm;
    if (auto wrap = g_vm_wrapper.load(std::memory_order_acquire)) {
        out_vm = wrap(host_vm);
    }
    if (!out_vm) {
        *n_vms = 0;
        return JNI_OK;
    }
    *n_vms = 1;
    if (vm_buf && buf_len > 0) {
        vm_buf[0] = static_cast<JavaVM*>(out_vm);
    }
    return JNI_OK;
}

}  // extern "C"

}  // namespace

void configure_ndk_host_java_vm(void* host_vm) {
    if (host_vm) g_fallback_host_vm.store(host_vm, std::memory_order_release);
}

void* ndk_host_java_vm() {
    return g_fallback_host_vm.load(std::memory_order_acquire);
}

void register_ndk_sync_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };
    reg("sync_merge", &bionic_sync_merge);
    reg("sync_file_info", &bionic_sync_file_info);
    reg("sync_file_info_free", &bionic_sync_file_info_free);
}

void register_ndk_nativehelper_symbols(const std::function<void(const char*, void*)>& add,
                                       void* (*wrap_java_vm)(void*)) {
    if (wrap_java_vm) g_vm_wrapper.store(wrap_java_vm, std::memory_order_release);
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };
    reg("AFileDescriptor_create", &bionic_AFileDescriptor_create);
    reg("AFileDescriptor_getFd", &bionic_AFileDescriptor_getFd);
    reg("AFileDescriptor_setFd", &bionic_AFileDescriptor_setFd);
    reg("JNI_GetDefaultJavaVMInitArgs", &bionic_JNI_GetDefaultJavaVMInitArgs);
    reg("JNI_CreateJavaVM", &bionic_JNI_CreateJavaVM);
    reg("JNI_GetCreatedJavaVMs", &bionic_JNI_GetCreatedJavaVMs);
}

}  // namespace artlet::guest
