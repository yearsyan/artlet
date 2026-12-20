#include "guest/ndk/ndk_apis.hpp"
#include <jni.h>

#include "platform/shared_region.hpp"
#include "guest/abi/bionic_dns.hpp"
#include "runtime/connectivity_errno.hpp"
#include <fcntl.h>
#include <unistd.h>

namespace artlet::guest {
namespace {

int bionic_ASharedMemory_create(const char* name, size_t size) {
    int fd = shared::create(name, size);
    if (fd < 0) dns::set_error(connectivity::android_errno(errno));
    return fd;
}

size_t bionic_ASharedMemory_getSize(int fd) {
    auto n = shared::size(fd);
    return n < 0 ? 0 : size_t(n);
}

int bionic_ASharedMemory_setProt(int fd, int prot) {
    int err = shared::protect(fd, prot);
    if (err) dns::set_error(connectivity::android_errno(err));
    return err ? -1 : 0;
}

}  // namespace

void register_ndk_shared_memory_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto ptr) {
        add(name, reinterpret_cast<void*>(ptr));
    };
    reg("ASharedMemory_create", &bionic_ASharedMemory_create);
    // frameworks/base/native/android/sharedmem.cpp: the Java object keeps
    // its own descriptor. The caller owns a close-on-exec duplicate.
    reg("ASharedMemory_dupFromJava", +[](JNIEnv* env, jobject object) -> int {
        if (!env || !object) return -1;
        jclass cls = env->FindClass("android/os/SharedMemory");
        if (!cls) return -1;
        auto get_fd = env->IsInstanceOf(object, cls) ? env->GetMethodID(cls, "getFd", "()I") : nullptr;
        env->DeleteLocalRef(cls);
        if (!get_fd) return -1;
        int fd = env->CallIntMethod(object, get_fd);
        return fd < 0 || env->ExceptionCheck() ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    });
    reg("ASharedMemory_getSize", &bionic_ASharedMemory_getSize);
    reg("ASharedMemory_setProt", &bionic_ASharedMemory_setProt);
}

}  // namespace artlet::guest
