// Copyright (C) 2017 The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0

// Host adaptation of frameworks/base/core/jni/android_hardware_HardwareBuffer.cpp.
// The Android class owns one reference through its NativeAllocationRegistry.
#include "runtime/capability_jni.hpp"
#include "graphics/hardware_buffer.hpp"

#include <unistd.h>

namespace artlet::runtime::art::capabilities {
namespace {
namespace hb = artlet::gfx::ahb;

hb::Buffer* ptr(jlong handle) { return reinterpret_cast<hb::Buffer*>(handle); }

hb::Desc description(jint w, jint h, jint format, jint layers, jlong usage) {
    return {uint32_t(w), uint32_t(h), uint32_t(layers), uint32_t(format), uint64_t(usage), 0, 0, 0};
}

jboolean supported(JNIEnv*, jclass, jint w, jint h, jint format, jint layers, jlong usage) {
    auto d = description(w, h, format, layers, usage);
    return hb::supported(&d);
}

jlong create(JNIEnv*, jclass, jint w, jint h, jint format, jint layers, jlong usage) {
    auto d = description(w, h, format, layers, usage);
    hb::Buffer* buffer = nullptr;
    if (hb::allocate(&d, &buffer)) return 0;
    return reinterpret_cast<jlong>(buffer);
}

thread_local void* g_ctor_tracked_handle = nullptr;
thread_local bool* g_ctor_disposed_flag = nullptr;

void dispose(void* handle) {
    if (handle && handle == g_ctor_tracked_handle && g_ctor_disposed_flag) {
        *g_ctor_disposed_flag = true;
    }
    hb::release(static_cast<hb::Buffer*>(handle));
}
jlong finalizer(JNIEnv*, jclass) { return reinterpret_cast<jlong>(&dispose); }
// These two methods are @CriticalNative in HardwareBuffer.java.
jlong estimate(jlong handle) { return hb::size(ptr(handle)); }
jlong get_id(jlong handle) {
    uint64_t id = 0;
    hb::get_id(ptr(handle), &id);
    return jlong(id);
}

template<auto field, class T = jint>
T get(JNIEnv*, jclass, jlong handle) {
    hb::Desc d{};
    hb::describe(ptr(handle), &d);
    return T(d.*field);
}

struct ParcelInfo {
    hb::Desc desc;
    uint64_t id;
};

void write_buffer(JNIEnv* env, jclass, jlong handle, jobject parcel) {
    auto cls = env->GetObjectClass(parcel);
    auto fd_cls = env->FindClass("java/io/FileDescriptor");
    auto descriptor = env->GetFieldID(fd_cls, "descriptor", "I");
    auto write = env->GetMethodID(cls, "writeByteArray", "([B)V");
    auto write_fd = env->GetMethodID(cls, "writeRawFileDescriptor", "(Ljava/io/FileDescriptor;)V");
    auto object = env->NewObject(fd_cls, env->GetMethodID(fd_cls, "<init>", "()V"));
    if (!object) return;
    ParcelInfo info{};
    hb::describe(ptr(handle), &info.desc);
    hb::get_id(ptr(handle), &info.id);
    auto bytes = env->NewByteArray(sizeof(info));
    if (!bytes) return;
    env->SetByteArrayRegion(bytes, 0, sizeof(info), reinterpret_cast<const jbyte*>(&info));
    env->CallVoidMethod(parcel, write, bytes);
    if (env->ExceptionCheck()) return;
    int fd = hb::duplicate_fd(ptr(handle));
    if (fd < 0) {
        env->ThrowNew(env->FindClass("android/os/BadParcelableException"), "Cannot duplicate buffer");
        return;
    }
    env->SetIntField(object, descriptor, fd);
    // AOSP Parcel duplicates the descriptor, preserving ownership on both sides.
    env->CallVoidMethod(parcel, write_fd, object);
    close(fd);
}

jlong read_buffer(JNIEnv* env, jclass, jobject parcel) {
    auto cls = env->GetObjectClass(parcel);
    auto read = env->GetMethodID(cls, "readByteArray", "([B)V");
    auto read_fd = env->GetMethodID(cls, "readRawFileDescriptor", "()Ljava/io/FileDescriptor;");
    auto descriptor = env->GetFieldID(env->FindClass("java/io/FileDescriptor"), "descriptor", "I");
    ParcelInfo info{};
    auto bytes = env->NewByteArray(sizeof(info));
    if (!bytes) return 0;
    env->CallVoidMethod(parcel, read, bytes);
    if (env->ExceptionCheck()) return 0;
    env->GetByteArrayRegion(bytes, 0, sizeof(info), reinterpret_cast<jbyte*>(&info));
    auto object = env->CallObjectMethod(parcel, read_fd);
    if (!object || env->ExceptionCheck()) return 0;
    int fd = env->GetIntField(object, descriptor);
    env->SetIntField(object, descriptor, -1);
    hb::Buffer* buffer = nullptr;
    if (hb::import_fd(fd, info.desc, info.id, &buffer)) return 0;
    return reinterpret_cast<jlong>(buffer);
}

void unsupported(JNIEnv* env) {
    env->ThrowNew(env->FindClass("java/lang/UnsupportedOperationException"),
                  "Host allocator does not support device gralloc metadata");
}

}  // namespace

ScopedHardwareBufferCtorGuard::ScopedHardwareBufferCtorGuard(void* handle, bool* disposed_flag)
    : prev_handle_(g_ctor_tracked_handle), prev_flag_(g_ctor_disposed_flag) {
    g_ctor_tracked_handle = handle;
    g_ctor_disposed_flag = disposed_flag;
}

ScopedHardwareBufferCtorGuard::~ScopedHardwareBufferCtorGuard() {
    g_ctor_tracked_handle = prev_handle_;
    g_ctor_disposed_flag = prev_flag_;
}

bool register_hardware_buffer(JNIEnv* env, std::string* error) {
    const JNINativeMethod methods[] = {
        method("nIsSupported", "(IIIIJ)Z", supported),
        method("nCreateHardwareBuffer", "(IIIIJ)J", create),
        method("nGetNativeFinalizer", "()J", finalizer),
        method("nEstimateSize", "(J)J", estimate),
        method("nGetId", "(J)J", get_id),
        method("nGetWidth", "(J)I", get<&hb::Desc::width>),
        method("nGetHeight", "(J)I", get<&hb::Desc::height>),
        method("nGetLayers", "(J)I", get<&hb::Desc::layers>),
        method("nGetFormat", "(J)I", get<&hb::Desc::format>),
        method("nGetUsage", "(J)J", get<&hb::Desc::usage, jlong>),
        method("nWriteHardwareBufferToParcel", "(JLandroid/os/Parcel;)V", write_buffer),
        method("nReadHardwareBufferFromParcel", "(Landroid/os/Parcel;)J", read_buffer),
        method("nCreateFromGraphicBuffer", "(Landroid/graphics/GraphicBuffer;)J",
               +[](JNIEnv* e, jclass, jobject) -> jlong { unsupported(e); return 0; }),
        method("nSetSmpte2094_50", "(J[BII)V",
               +[](JNIEnv* e, jclass, jlong, jbyteArray, jint, jint) { unsupported(e); }),
    };
    return install(env, error, "android/hardware/HardwareBuffer", methods);
}

}  // namespace artlet::runtime::art::capabilities
