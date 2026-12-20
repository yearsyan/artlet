#include "runtime/darwin_os.hpp"
#include "platform/darwin_allocate.hpp"
#include "runtime/os_jni.hpp"
#include "runtime/file_observer_darwin.hpp"

#include <cerrno>
#include <iterator>
#include <sys/socket.h>

namespace artlet::runtime::art {
namespace {

jfieldID observed_events;
jfieldID descriptor_field;

jint socket_domain(JNIEnv* env, jclass, jobject descriptor) {
    sockaddr_storage address{};
    socklen_t size = sizeof(address);
    int fd = env->GetIntField(descriptor, descriptor_field);
    // Return Android address families or negative Linux errno values.
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size)) {
        if (errno == EBADF) return -9;
        if (errno == ENOTSOCK) return -88;
        return -1;
    }
    switch (address.ss_family) {
        case AF_UNIX: return 1;
        case AF_INET: return 2;
        case AF_INET6: return 10;  // Linux AF_INET6.
        default: return -1;
    }
}

void allocate(JNIEnv* env, jclass, jobject descriptor, jlong offset, jlong length) {
    int fd = descriptor ? env->GetIntField(descriptor, descriptor_field) : -1;
    if (darwin::allocate_file(fd, 0, offset, length) == 0) return;
    int code = errno;
    if (code == EOPNOTSUPP || code == ENOTSUP) code = 95;
    else if (code == EOVERFLOW) code = 75;
    else if (code == EDQUOT) code = 122;
    throw_os_error(env, "posix_fallocate", code);
}

jboolean file_event(JNIEnv* env, jclass, jobject descriptor, jint mask) {
    return descriptor && record_file_event(env->GetIntField(descriptor, descriptor_field), mask);
}

void file_closed(JNIEnv*, jclass) {
    finish_file_close();
}

JNINativeMethod method(const char* name, const char* sig, void* fn) {
    return {const_cast<char*>(name), const_cast<char*>(sig), fn};
}

}  // namespace

void set_file_observer_mask(JNIEnv* env, jint mask) {
    if (!observed_events) return;
    jclass os = env->FindClass("dev/artlet/services/DarwinOs");
    if (!os) return;
    env->SetStaticIntField(os, observed_events, mask);
    env->DeleteLocalRef(os);
}

bool install_darwin_os(JNIEnv* env) {
    jclass type = env->FindClass("java/io/FileDescriptor");
    if (!type) return false;
    descriptor_field = env->GetFieldID(type, "descriptor", "I");
    env->DeleteLocalRef(type);
    if (!descriptor_field) return false;
    jclass os = env->FindClass("dev/artlet/services/DarwinOs");
    if (!os) return false;
    JNINativeMethod methods[] = {
        method("allocate", "(Ljava/io/FileDescriptor;JJ)V", reinterpret_cast<void*>(&allocate)),
        method("socketDomain", "(Ljava/io/FileDescriptor;)I",
               reinterpret_cast<void*>(&socket_domain)),
        method("fileEvent", "(Ljava/io/FileDescriptor;I)Z", reinterpret_cast<void*>(&file_event)),
        method("fileClosed", "()V", reinterpret_cast<void*>(&file_closed)),
    };
    if (env->RegisterNatives(os, methods, std::size(methods)) != JNI_OK) return false;
    observed_events = env->GetStaticFieldID(os, "observedEvents", "I");
    if (!observed_events) return false;
    jmethodID install = env->GetStaticMethodID(os, "install", "()V");
    if (!install) return false;
    env->CallStaticVoidMethod(os, install);
    env->DeleteLocalRef(os);
    return !env->ExceptionCheck();
}

}  // namespace artlet::runtime::art
