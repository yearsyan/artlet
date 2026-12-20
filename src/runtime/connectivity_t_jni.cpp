#include "connectivity_errno.hpp"
#include "host_network.hpp"

#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <sys/socket.h>

#include <iterator>

// Host implementation of Android 17 framework-connectivity-tiramisu-jni
// loaded by android.net.TrafficStats.<clinit>().
//
// Validates FileDescriptor / socket identity and reports -ENOPROTOOPT when the host
// lacks Android's eBPF per-UID traffic-accounting hooks. TrafficStats.SocketTagger
// preserves per-thread tag state in Java and treats negative errno values as non-fatal
// while normal socket I/O continues unaffected.

namespace {

jfieldID g_fld_fd_descriptor = nullptr;

int validate_socket_fd(JNIEnv* env, jobject java_fd) {
    if (!java_fd || !g_fld_fd_descriptor) {
        return -EBADF;
    }
    const int fd = env->GetIntField(java_fd, g_fld_fd_descriptor);
    if (fd < 0) {
        return -EBADF;
    }
    if (::fcntl(fd, F_GETFD) < 0) {
        return -artlet::connectivity::android_errno(errno ? errno : EBADF);
    }
    int sock_type = 0;
    socklen_t len = sizeof(sock_type);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &sock_type, &len) < 0) {
        return -artlet::connectivity::android_errno(errno ? errno : ENOTSOCK);
    }
    return fd;
}

jint native_tag_socket_fd(JNIEnv* env, jclass, jobject java_fd, jint tag, jint uid) {
    const int fd_or_err = validate_socket_fd(env, java_fd);
    if (fd_or_err < 0) {
        return fd_or_err;
    }
    return artlet::connectivity::tag_socket(fd_or_err, tag, uid, false);
}

jint native_untag_socket_fd(JNIEnv* env, jclass, jobject java_fd) {
    const int fd_or_err = validate_socket_fd(env, java_fd);
    if (fd_or_err < 0) {
        return fd_or_err;
    }
    return artlet::connectivity::tag_socket(fd_or_err, 0, 0, true);
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    if (!vm || vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }

    jclass fd_cls = env->FindClass("java/io/FileDescriptor");
    if (!fd_cls) {
        return JNI_ERR;
    }
    g_fld_fd_descriptor = env->GetFieldID(fd_cls, "descriptor", "I");
    env->DeleteLocalRef(fd_cls);
    if (!g_fld_fd_descriptor) {
        return JNI_ERR;
    }

    jclass ts_cls = env->FindClass("android/net/TrafficStats");
    if (!ts_cls) {
        env->ExceptionClear();
        return JNI_VERSION_1_6;
    }
    const JNINativeMethod methods[] = {
        {const_cast<char*>("native_tagSocketFd"),
         const_cast<char*>("(Ljava/io/FileDescriptor;II)I"),
         reinterpret_cast<void*>(&native_tag_socket_fd)},
        {const_cast<char*>("native_untagSocketFd"),
         const_cast<char*>("(Ljava/io/FileDescriptor;)I"),
         reinterpret_cast<void*>(&native_untag_socket_fd)},
    };
    const jint rc = env->RegisterNatives(ts_cls, methods, static_cast<jint>(std::size(methods)));
    env->DeleteLocalRef(ts_cls);
    return rc == JNI_OK ? JNI_VERSION_1_6 : JNI_ERR;
}
