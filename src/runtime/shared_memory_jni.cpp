#include "runtime/os_jni.hpp"
#include "platform/shared_region.hpp"

#include <cerrno>
#include <fcntl.h>

namespace artlet::runtime::art {
namespace {
jfieldID descriptor;

jobject create(JNIEnv* env, jclass, jstring, jint size) {
    if (size <= 0) {
        throw_os_error(env, "ashmem_create_region", EINVAL);
        return nullptr;
    }
    auto type = env->FindClass("java/io/FileDescriptor");
    auto out = type ? env->AllocObject(type) : nullptr;
    if (!out) return nullptr;
    int fd = shared::create(nullptr, size);
    if (fd < 0) {
        throw_os_error(env, "ashmem_create_region", errno);
        return nullptr;
    }
    env->SetIntField(out, descriptor, fd);
    return out;
}

int get_fd(JNIEnv* env, jobject obj) {
    return obj ? env->GetIntField(obj, descriptor) : -1;
}

jint region_size(JNIEnv* env, jclass, jobject obj) {
    auto size = shared::size(get_fd(env, obj));
    return size > INT32_MAX ? -1 : jint(size);
}

jint protect(JNIEnv* env, jclass, jobject obj, jint prot) {
    return shared::protect(get_fd(env, obj), prot);
}

void check_mapping(JNIEnv* env, jclass, jobject obj, jint prot, jlong offset, jlong count) {
    int error = shared::check(get_fd(env, obj), prot, offset, count);
    if (error) throw_os_error(env, "mmap", error);
}

#ifdef __APPLE__
jint seals(JNIEnv* env, jclass, jobject obj) {
    int fd = get_fd(env, obj);
    int value = shared::seals(fd);
    if (value >= 0) return value;
    throw_os_error(env, "fcntl", fd < 0 ? EBADF : EINVAL);
    return -1;
}
#endif

jint file_size(JNIEnv* env, jclass cls, jobject obj) {
    if (fcntl(get_fd(env, obj), F_GETFD) < 0) {
        env->ThrowNew(env->FindClass("java/io/IOException"), "Invalid descriptor");
        return -1;
    }
    return region_size(env, cls, obj);
}

jboolean pin(JNIEnv* env, jclass cls, jobject obj, jboolean) {
    if (region_size(env, cls, obj) < 0)
        env->ThrowNew(env->FindClass("java/io/IOException"), "Invalid memory file");
    return false;  // Neither host discards region contents on unpin.
}

template <size_t N>
bool bind(JNIEnv* env, const char* name, const JNINativeMethod (&methods)[N]) {
    auto type = env->FindClass(name);
    return type && env->RegisterNatives(type, methods, N) == JNI_OK;
}
}  // namespace

bool register_shared_memory(JNIEnv* env) {
    auto type = env->FindClass("java/io/FileDescriptor");
    descriptor = type ? env->GetFieldID(type, "descriptor", "I") : nullptr;
    if (!descriptor) return false;
#define METHOD(name, sig, fn)                                                                      \
    { const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(&fn) }
    const JNINativeMethod shared[] = {
        METHOD("nCreate", "(Ljava/lang/String;I)Ljava/io/FileDescriptor;", create),
        METHOD("nGetSize", "(Ljava/io/FileDescriptor;)I", region_size),
        METHOD("nSetProt", "(Ljava/io/FileDescriptor;I)I", protect),
    };
    const JNINativeMethod file[] = {
        METHOD("native_pin", "(Ljava/io/FileDescriptor;Z)Z", pin),
        METHOD("native_get_size", "(Ljava/io/FileDescriptor;)I", file_size),
    };
    if (!bind(env, "android/os/SharedMemory", shared) || !bind(env, "android/os/MemoryFile", file))
        return false;
#ifdef __APPLE__
    const JNINativeMethod darwin[] = {
        METHOD("sharedSeals", "(Ljava/io/FileDescriptor;)I", seals),
    };
    if (!bind(env, "dev/artlet/services/DarwinOs", darwin)) return false;
#endif
    const JNINativeMethod files[] = {
        METHOD("checkSharedMapping", "(Ljava/io/FileDescriptor;IJJ)V", check_mapping),
    };
#undef METHOD
    return bind(env, "dev/artlet/services/HostProcfs", files);
}

}  // namespace artlet::runtime::art
