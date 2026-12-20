// Copyright (C) 2017 The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0

// Host routes for frameworks/base/native/android/{surface_texture,hardware_buffer_jni}.cpp.
// Reuse the Java framework's peers, with one owning reference per returned wrapper.
#include "guest/ndk/ndk_apis.hpp"
#include "graphics/hardware_buffer.hpp"
#include "graphics/host_surface_texture.hpp"

#include <cerrno>
#include <jni.h>
#include <new>

namespace artlet::guest {
namespace {
namespace hb = gfx::ahb;
auto& textures() { return gfx::HostSurfaceTextureRegistry::instance(); }

jlong native_field(JNIEnv* env, jobject obj, const char* type, const char* field) {
    if (!obj) return 0;
    auto cls = env->FindClass(type);
    if (!cls) return 0;
    auto id = env->IsInstanceOf(obj, cls) ? env->GetFieldID(cls, field, "J") : nullptr;
    env->DeleteLocalRef(cls);
    return id ? env->GetLongField(obj, id) : 0;
}

hb::Buffer* from_hardware_buffer(JNIEnv* env, jobject obj) {
    // Borrowed reference. A caller retaining this past Java close must acquire it.
    return reinterpret_cast<hb::Buffer*>(native_field(
            env, obj, "android/hardware/HardwareBuffer", "mNativeObject"));
}

jobject to_hardware_buffer(JNIEnv* env, hb::Buffer* buffer) {
    if (!buffer) return nullptr;
    auto cls = env->FindClass("android/hardware/HardwareBuffer");
    if (!cls) return nullptr;
    auto ctor = env->GetMethodID(cls, "<init>", "(J)V");
    jobject result = nullptr;
    if (ctor) {
        hb::acquire(buffer);
        result = env->NewObject(cls, ctor, reinterpret_cast<jlong>(buffer));
        if (!result) hb::release(buffer);
    }
    env->DeleteLocalRef(cls);
    return result;
}

struct Texture {
    JavaVM* vm;
    jobject owner;
    uint64_t id;
};

Texture* from_surface_texture(JNIEnv* env, jobject obj) {
    const auto id = native_field(env, obj, "android/graphics/SurfaceTexture", "mSurfaceTexture");
    JavaVM* vm = nullptr;
    if (!id || textures().is_released(id) || env->GetJavaVM(&vm) != JNI_OK) return nullptr;
    auto* st = new (std::nothrow) Texture{vm, nullptr, uint64_t(id)};
    if (st && !(st->owner = env->NewGlobalRef(obj))) {
        delete st;
        return nullptr;
    }
    return st;
}

void release_texture(Texture* st) {
    if (!st) return;
    // ASurfaceTexture_release drops the wrapper, not the Java consumer.
    JNIEnv* env = nullptr;
    bool attach = st->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED;
    if (attach) st->vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr);
    if (env) {
        env->DeleteGlobalRef(st->owner);
        if (attach) st->vm->DetachCurrentThread();
    }
    delete st;
}

}  // namespace

void register_ndk_graphics_symbols(const std::function<void(const char*, void*)>& add,
                                   void (*acquire_window)(void*)) {
    static const auto acquire = acquire_window;
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(+fn)); };
    reg("ASurfaceTexture_fromSurfaceTexture", from_surface_texture);
    reg("ASurfaceTexture_release", release_texture);
    reg("ASurfaceTexture_acquireANativeWindow", [](Texture* t) -> void* {
        return t ? textures().acquire_native_window(t->id, acquire) : nullptr;
    });
    reg("ASurfaceTexture_attachToGLContext", [](Texture* t, uint32_t name) {
        return t ? textures().attach_to_gl_context(t->id, name) : -EINVAL;
    });
    reg("ASurfaceTexture_detachFromGLContext", [](Texture* t) {
        return t ? textures().detach_from_gl_context(t->id) : -EINVAL;
    });
    reg("ASurfaceTexture_updateTexImage", [](Texture* t) {
        return t ? textures().update_tex_image(t->id) : -EINVAL;
    });
    reg("ASurfaceTexture_getTransformMatrix", [](Texture* t, float* matrix) {
        if (t) textures().get_transform_matrix(t->id, matrix);
    });
    reg("ASurfaceTexture_getTimestamp", [](Texture* t) -> int64_t {
        return t ? textures().get_timestamp(t->id) : 0;
    });
    reg("AHardwareBuffer_fromHardwareBuffer", from_hardware_buffer);
    reg("AHardwareBuffer_toHardwareBuffer", to_hardware_buffer);
    reg("AHardwareBuffer_allocate", hb::allocate);
    reg("AHardwareBuffer_acquire", hb::acquire);
    reg("AHardwareBuffer_release", hb::release);
    reg("AHardwareBuffer_describe", hb::describe);
    reg("AHardwareBuffer_getId", hb::get_id);
    reg("AHardwareBuffer_getNativeHandle", hb::native_handle);
    reg("AHardwareBuffer_isSupported", hb::supported);
    reg("AHardwareBuffer_lock", hb::lock);
    reg("AHardwareBuffer_lockAndGetInfo", hb::lock_info);
    reg("AHardwareBuffer_lockPlanes", hb::lock_planes);
    reg("AHardwareBuffer_unlock", hb::unlock);
    reg("AHardwareBuffer_sendHandleToUnixSocket", hb::send_handle);
    reg("AHardwareBuffer_recvHandleFromUnixSocket", hb::recv_handle);
}

}  // namespace artlet::guest
