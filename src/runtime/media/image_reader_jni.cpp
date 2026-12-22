#include "runtime/media/image_reader_queue.hpp"

#include "graphics/host_surface_registry.hpp"
#include "runtime/capability_jni.hpp"

#include <mutex>

namespace artlet::runtime::art::media {
namespace {

struct ImageReaderJniRefs {
    JavaVM* vm = nullptr;
    jclass reader_cls = nullptr;
    jfieldID reader_native_ctx_fid = nullptr;
    jmethodID reader_post_event_mid = nullptr;

    jclass surface_image_cls = nullptr;
    jfieldID img_native_buf_fid = nullptr;
    jfieldID img_timestamp_fid = nullptr;
    jfieldID img_dataspace_fid = nullptr;
    jfieldID img_transform_fid = nullptr;
    jfieldID img_scaling_mode_fid = nullptr;
    jfieldID img_hw_format_fid = nullptr;

    jclass surface_plane_cls = nullptr;
    jmethodID surface_plane_ctor = nullptr;

    jclass hw_buffer_cls = nullptr;
    jmethodID hw_buffer_ctor = nullptr;

    jclass surface_cls = nullptr;
    jfieldID surface_native_fid = nullptr;
};

std::mutex g_ir_jni_mu;
ImageReaderJniRefs g_ir_jni;

void throw_ex(JNIEnv* env, const char* cls_name, const char* msg) {
    if (!env) return;
    jclass cls = env->FindClass(cls_name);
    if (cls) {
        env->ThrowNew(cls, msg ? msg : "");
        env->DeleteLocalRef(cls);
    }
}

thread_local bool g_ir_thread_attached_by_us = false;

JNIEnv* ensure_notify_thread_env(JavaVM* vm) {
    if (!vm) return nullptr;
    JNIEnv* env = nullptr;
    const jint rc = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (rc == JNI_OK) return env;
    if (rc == JNI_EDETACHED) {
        JavaVMAttachArgs args{};
        args.version = JNI_VERSION_1_6;
        args.name = const_cast<char*>("ArtletImageReaderNotify");
        if (vm->AttachCurrentThreadAsDaemon(reinterpret_cast<void**>(&env), &args) == JNI_OK) {
            g_ir_thread_attached_by_us = true;
            return env;
        }
    }
    return nullptr;
}

void detach_notify_thread() {
    if (!g_ir_thread_attached_by_us) return;
    JavaVM* vm = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_ir_jni_mu);
        vm = g_ir_jni.vm;
    }
    g_ir_thread_attached_by_us = false;
    if (vm) {
        vm->DetachCurrentThread();
    }
}

void post_event_to_java(jobject weak_ref_global) {
    if (!weak_ref_global) return;
    JavaVM* vm = nullptr;
    jclass reader_cls = nullptr;
    jmethodID post_mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_ir_jni_mu);
        vm = g_ir_jni.vm;
        reader_cls = g_ir_jni.reader_cls;
        post_mid = g_ir_jni.reader_post_event_mid;
    }
    if (!vm || !reader_cls || !post_mid) return;

    JNIEnv* env = ensure_notify_thread_env(vm);
    if (!env) return;
    env->CallStaticVoidMethod(reader_cls, post_mid, weak_ref_global);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
}

void release_weak_ref_global(jobject weak_ref_global) {
    if (!weak_ref_global) return;
    JavaVM* vm = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_ir_jni_mu);
        vm = g_ir_jni.vm;
    }
    if (!vm) return;
    JNIEnv* env = ensure_notify_thread_env(vm);
    if (env) {
        env->DeleteGlobalRef(weak_ref_global);
    }
}

uint64_t get_reader_id(JNIEnv* env, jobject thiz) {
    if (!env || !thiz || !g_ir_jni.reader_native_ctx_fid) return 0;
    const jlong id = env->GetLongField(thiz, g_ir_jni.reader_native_ctx_fid);
    return id > 0 ? static_cast<uint64_t>(id) : 0;
}

uint64_t get_slot_id(JNIEnv* env, jobject surface_image) {
    if (!env || !surface_image || !g_ir_jni.img_native_buf_fid) return 0;
    const jlong id = env->GetLongField(surface_image, g_ir_jni.img_native_buf_fid);
    return id > 0 ? static_cast<uint64_t>(id) : 0;
}

// ---- ImageReader native methods ----

void ir_native_class_init(JNIEnv*, jclass) {}

void ir_native_init(JNIEnv* env,
                    jobject thiz,
                    jobject weak_self,
                    jint width,
                    jint height,
                    jint max_images,
                    jlong usage,
                    jint hal_format,
                    jint hal_dataspace) {
    jobject weak_global = weak_self ? env->NewGlobalRef(weak_self) : nullptr;
    std::string err;
    const uint64_t reader_id = ImageReaderRegistry::instance().create_reader(
        width,
        height,
        max_images,
        static_cast<uint64_t>(usage),
        hal_format,
        hal_dataspace,
        weak_global,
        &err);
    if (reader_id == 0) {
        if (weak_global) env->DeleteGlobalRef(weak_global);
        throw_ex(env, "java/lang/UnsupportedOperationException",
                 err.empty() ? "Failed to initialize ImageReader" : err.c_str());
        return;
    }
    if (g_ir_jni.reader_native_ctx_fid) {
        env->SetLongField(thiz, g_ir_jni.reader_native_ctx_fid, static_cast<jlong>(reader_id));
    }
}

void ir_native_close(JNIEnv* env, jobject thiz) {
    const uint64_t reader_id = get_reader_id(env, thiz);
    if (g_ir_jni.reader_native_ctx_fid) {
        env->SetLongField(thiz, g_ir_jni.reader_native_ctx_fid, 0);
    }
    if (reader_id != 0) {
        ImageReaderRegistry::instance().close_reader(reader_id);
    }
}

jobject ir_native_get_surface(JNIEnv* env, jobject thiz) {
    const uint64_t reader_id = get_reader_id(env, thiz);
    const uint64_t sid = ImageReaderRegistry::instance().surface_id_for_reader(reader_id);
    if (sid == 0) return nullptr;
    auto surface = static_cast<jobject>(
        gfx::HostSurfaceRegistry::instance().create_java_surface(env, sid));
    if (surface && g_ir_jni.surface_native_fid) {
        const jlong native_ptr = env->GetLongField(surface, g_ir_jni.surface_native_fid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (native_ptr != 0) {
            gfx::HostSurfaceRegistry::instance().record_native_surface_ptr(native_ptr, sid);
        }
    }
    return surface;
}

jint ir_native_image_setup(JNIEnv* env, jobject thiz, jobject image) {
    if (!image) {
        throw_ex(env, "java/lang/IllegalArgumentException", "image was null");
        return 1;
    }
    const uint64_t reader_id = get_reader_id(env, thiz);
    std::shared_ptr<ImageSlot> slot;
    const int32_t rc = ImageReaderRegistry::instance().acquire_next(reader_id, &slot);
    if (rc != 0 || !slot) {
        return static_cast<jint>(rc);
    }
    if (g_ir_jni.img_native_buf_fid) {
        env->SetLongField(image, g_ir_jni.img_native_buf_fid, static_cast<jlong>(slot->slot_id));
    }
    if (g_ir_jni.img_timestamp_fid) {
        env->SetLongField(image, g_ir_jni.img_timestamp_fid, static_cast<jlong>(slot->timestamp_ns));
    }
    if (g_ir_jni.img_dataspace_fid) {
        env->SetIntField(image, g_ir_jni.img_dataspace_fid, static_cast<jint>(slot->dataspace));
    }
    if (g_ir_jni.img_transform_fid) {
        env->SetIntField(image, g_ir_jni.img_transform_fid, 0);
    }
    if (g_ir_jni.img_scaling_mode_fid) {
        env->SetIntField(image, g_ir_jni.img_scaling_mode_fid, 0);
    }
    if (g_ir_jni.img_hw_format_fid) {
        env->SetIntField(image, g_ir_jni.img_hw_format_fid, static_cast<jint>(slot->hal_format));
    }
    return 0;
}

void ir_native_release_image(JNIEnv* env, jobject thiz, jobject image) {
    const uint64_t reader_id = get_reader_id(env, thiz);
    const uint64_t slot_id = get_slot_id(env, image);
    if (image && g_ir_jni.img_native_buf_fid) {
        env->SetLongField(image, g_ir_jni.img_native_buf_fid, 0);
    }
    if (slot_id != 0) {
        ImageReaderRegistry::instance().release_image(reader_id, slot_id);
    }
}

jint ir_native_detach_image(JNIEnv* env, jobject, jobject, jboolean) {
    throw_ex(env, "java/lang/UnsupportedOperationException",
             "ImageReader.detachImage is not supported on Artlet host backend");
    return -1;
}

void ir_native_discard_free_buffers(JNIEnv* env, jobject thiz) {
    const uint64_t reader_id = get_reader_id(env, thiz);
    if (reader_id != 0) {
        ImageReaderRegistry::instance().discard_free_buffers(reader_id);
    }
}

jobject ir_native_create_image_planes(JNIEnv* env,
                                      jclass,
                                      jint,
                                      jobject,
                                      jint,
                                      jint,
                                      jint,
                                      jint,
                                      jint,
                                      jint) {
    throw_ex(env, "java/lang/UnsupportedOperationException",
             "GraphicBuffer ImagePlane creation is not supported");
    return nullptr;
}

void ir_native_unlock_graphic_buffer(JNIEnv*, jclass, jobject) {}

// ---- ImageReader$SurfaceImage native methods ----

jobjectArray si_native_create_planes(JNIEnv* env,
                                     jobject thiz,
                                     jint /*num_planes*/,
                                     jint /*hal_format*/,
                                     jlong /*usage*/) {
    if (!g_ir_jni.surface_plane_cls || !g_ir_jni.surface_plane_ctor) {
        throw_ex(env, "java/lang/IllegalStateException", "SurfacePlane JNI bindings unavailable");
        return nullptr;
    }
    const uint64_t slot_id = get_slot_id(env, thiz);
    std::vector<ImagePlaneView> views;
    if (!ImageReaderRegistry::instance().lock_slot_planes(slot_id, &views)) {
        throw_ex(env, "java/lang/IllegalStateException", "Image buffer is closed or unreadable");
        return nullptr;
    }
    jobjectArray arr = env->NewObjectArray(static_cast<jsize>(views.size()),
                                           g_ir_jni.surface_plane_cls,
                                           nullptr);
    if (!arr) return nullptr;
    for (size_t i = 0; i < views.size(); ++i) {
        jobject direct_buf = env->NewDirectByteBuffer(views[i].data,
                                                      static_cast<jlong>(views[i].length));
        if (!direct_buf || env->ExceptionCheck()) {
            env->DeleteLocalRef(arr);
            return nullptr;
        }
        jobject plane = env->NewObject(g_ir_jni.surface_plane_cls,
                                       g_ir_jni.surface_plane_ctor,
                                       thiz,
                                       static_cast<jint>(views[i].row_stride),
                                       static_cast<jint>(views[i].pixel_stride),
                                       direct_buf);
        env->DeleteLocalRef(direct_buf);
        if (!plane || env->ExceptionCheck()) {
            env->DeleteLocalRef(arr);
            return nullptr;
        }
        env->SetObjectArrayElement(arr, static_cast<jsize>(i), plane);
        env->DeleteLocalRef(plane);
    }
    return arr;
}

jint si_native_get_width(JNIEnv* env, jobject thiz) {
    auto slot = ImageReaderRegistry::instance().find_acquired_slot(get_slot_id(env, thiz));
    return slot ? static_cast<jint>(slot->width) : -1;
}

jint si_native_get_height(JNIEnv* env, jobject thiz) {
    auto slot = ImageReaderRegistry::instance().find_acquired_slot(get_slot_id(env, thiz));
    return slot ? static_cast<jint>(slot->height) : -1;
}

jint si_native_get_format(JNIEnv* env, jobject thiz, jint reader_format) {
    auto slot = ImageReaderRegistry::instance().find_acquired_slot(get_slot_id(env, thiz));
    if (!slot) return reader_format;
    constexpr int32_t kDataspaceJfif = (2 << 16) | (3 << 22) | (1 << 27);
    if (slot->hal_format == 0x21 &&
        (slot->dataspace == 0 || slot->dataspace == kDataspaceJfif)) {
        return 0x100;  // BLOB + JFIF/default -> ImageFormat.JPEG
    }
    return static_cast<jint>(slot->hal_format);
}

jint si_native_get_fence_fd(JNIEnv*, jobject) {
    return -1;  // CPU-generated frame is already complete.
}

jobject si_native_get_hardware_buffer(JNIEnv* env, jobject thiz) {
    if (!g_ir_jni.hw_buffer_cls || !g_ir_jni.hw_buffer_ctor) return nullptr;
    // Allocate the Java wrapper before retaining the native buffer so OOM on
    // object allocation cannot leak or race buffer ownership.
    jobject obj = env->AllocObject(g_ir_jni.hw_buffer_cls);
    if (!obj || env->ExceptionCheck()) {
        if (obj) env->DeleteLocalRef(obj);
        return nullptr;
    }
    gfx::ahb::Buffer* buf =
        ImageReaderRegistry::instance().retain_slot_hardware_buffer(get_slot_id(env, thiz));
    if (!buf) {
        env->DeleteLocalRef(obj);
        return nullptr;
    }
    bool disposed_in_ctor = false;
    {
        capabilities::ScopedHardwareBufferCtorGuard guard(buf, &disposed_in_ctor);
        env->CallVoidMethod(obj, g_ir_jni.hw_buffer_ctor, reinterpret_cast<jlong>(buf));
    }
    if (env->ExceptionCheck()) {
        if (!disposed_in_ctor) {
            gfx::ahb::release(buf);
        }
        env->DeleteLocalRef(obj);
        return nullptr;
    }
    return obj;
}

}  // namespace

bool register_image_reader_jni(JNIEnv* env, std::string* error) {
    using capabilities::install;
    using capabilities::method;

    JavaVM* vm = nullptr;
    env->GetJavaVM(&vm);

    jclass reader_local = env->FindClass("android/media/ImageReader");
    if (!reader_local) {
        env->ExceptionClear();
        return true;  // Bare libcore runtime pack.
    }
    jclass si_local = env->FindClass("android/media/ImageReader$SurfaceImage");
    jclass sp_local = env->FindClass("android/media/ImageReader$SurfaceImage$SurfacePlane");
    jclass hb_local = env->FindClass("android/hardware/HardwareBuffer");
    jclass surf_local = env->FindClass("android/view/Surface");
    if (!si_local || !sp_local) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(reader_local);
        if (si_local) env->DeleteLocalRef(si_local);
        if (sp_local) env->DeleteLocalRef(sp_local);
        if (hb_local) env->DeleteLocalRef(hb_local);
        if (surf_local) env->DeleteLocalRef(surf_local);
        if (error) *error = "Failed to locate ImageReader$SurfaceImage classes";
        return false;
    }

    // Register native methods BEFORE calling GetFieldID / GetMethodID, because JNI
    // field/method lookups trigger ImageReader.<clinit>() -> nativeClassInit().
    const JNINativeMethod reader_methods[] = {
        method("nativeClassInit", "()V", ir_native_class_init),
        method("nativeClose", "()V", ir_native_close),
        method("nativeCreateImagePlanes",
               "(ILandroid/graphics/GraphicBuffer;IIIIII)[Landroid/media/ImageReader$ImagePlane;",
               ir_native_create_image_planes),
        method("nativeDetachImage", "(Landroid/media/Image;Z)I", ir_native_detach_image),
        method("nativeDiscardFreeBuffers", "()V", ir_native_discard_free_buffers),
        method("nativeGetSurface", "()Landroid/view/Surface;", ir_native_get_surface),
        method("nativeImageSetup", "(Landroid/media/Image;)I", ir_native_image_setup),
        method("nativeInit", "(Ljava/lang/Object;IIIJII)V", ir_native_init),
        method("nativeReleaseImage", "(Landroid/media/Image;)V", ir_native_release_image),
        method("nativeUnlockGraphicBuffer", "(Landroid/graphics/GraphicBuffer;)V",
               ir_native_unlock_graphic_buffer),
    };
    if (!install(env, error, "android/media/ImageReader", reader_methods)) {
        env->DeleteLocalRef(reader_local);
        env->DeleteLocalRef(si_local);
        env->DeleteLocalRef(sp_local);
        if (hb_local) env->DeleteLocalRef(hb_local);
        if (surf_local) env->DeleteLocalRef(surf_local);
        return false;
    }

    const JNINativeMethod surface_image_methods[] = {
        method("nativeCreatePlanes", "(IIJ)[Landroid/media/ImageReader$SurfaceImage$SurfacePlane;",
               si_native_create_planes),
        method("nativeGetFenceFd", "()I", si_native_get_fence_fd),
        method("nativeGetFormat", "(I)I", si_native_get_format),
        method("nativeGetHardwareBuffer", "()Landroid/hardware/HardwareBuffer;",
               si_native_get_hardware_buffer),
        method("nativeGetHeight", "()I", si_native_get_height),
        method("nativeGetWidth", "()I", si_native_get_width),
    };
    if (!install(env, error, "android/media/ImageReader$SurfaceImage", surface_image_methods)) {
        env->DeleteLocalRef(reader_local);
        env->DeleteLocalRef(si_local);
        env->DeleteLocalRef(sp_local);
        if (hb_local) env->DeleteLocalRef(hb_local);
        if (surf_local) env->DeleteLocalRef(surf_local);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_ir_jni_mu);
        g_ir_jni.vm = vm;
        g_ir_jni.reader_cls = static_cast<jclass>(env->NewGlobalRef(reader_local));
        g_ir_jni.reader_native_ctx_fid = env->GetFieldID(reader_local, "mNativeContext", "J");
        g_ir_jni.reader_post_event_mid =
            env->GetStaticMethodID(reader_local, "postEventFromNative", "(Ljava/lang/Object;)V");

        g_ir_jni.surface_image_cls = static_cast<jclass>(env->NewGlobalRef(si_local));
        g_ir_jni.img_native_buf_fid = env->GetFieldID(si_local, "mNativeBuffer", "J");
        g_ir_jni.img_timestamp_fid = env->GetFieldID(si_local, "mTimestamp", "J");
        g_ir_jni.img_dataspace_fid = env->GetFieldID(si_local, "mDataSpace", "I");
        g_ir_jni.img_transform_fid = env->GetFieldID(si_local, "mTransform", "I");
        g_ir_jni.img_scaling_mode_fid = env->GetFieldID(si_local, "mScalingMode", "I");
        g_ir_jni.img_hw_format_fid = env->GetFieldID(si_local, "mHardwareBufferFormat", "I");

        g_ir_jni.surface_plane_cls = static_cast<jclass>(env->NewGlobalRef(sp_local));
        g_ir_jni.surface_plane_ctor = env->GetMethodID(
            sp_local, "<init>",
            "(Landroid/media/ImageReader$SurfaceImage;IILjava/nio/ByteBuffer;)V");

        if (hb_local) {
            g_ir_jni.hw_buffer_cls = static_cast<jclass>(env->NewGlobalRef(hb_local));
            g_ir_jni.hw_buffer_ctor = env->GetMethodID(hb_local, "<init>", "(J)V");
        }
        if (surf_local) {
            g_ir_jni.surface_cls = static_cast<jclass>(env->NewGlobalRef(surf_local));
            g_ir_jni.surface_native_fid = env->GetFieldID(surf_local, "mNativeObject", "J");
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
    }

    env->DeleteLocalRef(reader_local);
    env->DeleteLocalRef(si_local);
    env->DeleteLocalRef(sp_local);
    if (hb_local) env->DeleteLocalRef(hb_local);
    if (surf_local) env->DeleteLocalRef(surf_local);

    ImageReaderRegistry::instance().set_jni_callbacks(
        &post_event_to_java, &release_weak_ref_global, &detach_notify_thread);
    return true;
}

void shutdown_image_reader_jni(JavaVM* vm) {
    ImageReaderRegistry::instance().shutdown();
    JNIEnv* env = nullptr;
    if (vm && vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        env = nullptr;
    }
    std::lock_guard<std::mutex> lock(g_ir_jni_mu);
    if (env) {
        if (g_ir_jni.reader_cls) env->DeleteGlobalRef(g_ir_jni.reader_cls);
        if (g_ir_jni.surface_image_cls) env->DeleteGlobalRef(g_ir_jni.surface_image_cls);
        if (g_ir_jni.surface_plane_cls) env->DeleteGlobalRef(g_ir_jni.surface_plane_cls);
        if (g_ir_jni.hw_buffer_cls) env->DeleteGlobalRef(g_ir_jni.hw_buffer_cls);
        if (g_ir_jni.surface_cls) env->DeleteGlobalRef(g_ir_jni.surface_cls);
    }
    g_ir_jni = {};
}

}  // namespace artlet::runtime::art::media
