#include "runtime/camera/camera_frame_router.hpp"

#include "graphics/host_surface_registry.hpp"
#include "runtime/capability_jni.hpp"
#include "runtime/opengl_jni.hpp"

#include <cerrno>

namespace artlet::runtime::art::camera {
namespace {

constexpr jint kBadValue = -EINVAL;

bool query_surface_desc(JNIEnv* env, jobject surface, gfx::CameraSurfaceDesc* out) {
    if (!env || !surface || !out) return false;
    const uint64_t sid = surface_id_from_java_surface(env, surface);
    if (sid == 0) return false;
    return gfx::HostSurfaceRegistry::instance().describe_camera_surface(sid, out) && out->alive;
}

jint su_detect_dimens(JNIEnv* env, jclass, jobject surface, jintArray out_dimens) {
    if (!surface || !out_dimens || env->GetArrayLength(out_dimens) < 2) {
        return kBadValue;
    }
    gfx::CameraSurfaceDesc desc{};
    if (!query_surface_desc(env, surface, &desc) || desc.width <= 0 || desc.height <= 0) {
        return kBadValue;
    }
    jint vals[2] = {desc.width, desc.height};
    env->SetIntArrayRegion(out_dimens, 0, 2, vals);
    return 0;
}

jint su_detect_type(JNIEnv* env, jclass, jobject surface) {
    gfx::CameraSurfaceDesc desc{};
    if (!query_surface_desc(env, surface, &desc)) return kBadValue;
    return desc.hal_format;
}

jint su_detect_dataspace(JNIEnv* env, jclass, jobject surface) {
    gfx::CameraSurfaceDesc desc{};
    if (!query_surface_desc(env, surface, &desc)) return kBadValue;
    return desc.dataspace;
}

jlong su_detect_usage(JNIEnv* env, jclass, jobject surface) {
    gfx::CameraSurfaceDesc desc{};
    if (!query_surface_desc(env, surface, &desc)) {
        jclass ex = env->FindClass("java/lang/IllegalArgumentException");
        if (ex) {
            env->ThrowNew(ex, "Surface was abandoned");
            env->DeleteLocalRef(ex);
        }
        return 0;
    }
    return static_cast<jlong>(desc.usage);
}

jlong su_get_surface_id(JNIEnv* env, jclass, jobject surface) {
    gfx::CameraSurfaceDesc desc{};
    if (!query_surface_desc(env, surface, &desc)) return 0;
    return static_cast<jlong>(desc.surface_id);
}

jlong su_get_surface_unique_id(JNIEnv* env, jclass, jobject surface) {
    gfx::CameraSurfaceDesc desc{};
    if (!query_surface_desc(env, surface, &desc)) return 0;
    return static_cast<jlong>((desc.generation << 32) | (desc.surface_id & 0xffffffffull));
}

// ---- CameraDeviceImpl FMQ bypass natives ----
// HostCameraService always delivers inline CameraMetadataInfo.metadata(...) (union tag 1),
// so FMQ reader handles remain 0 and nativeReadResultMetadata is never expected to run.

jlong cdi_create_fmq_reader(JNIEnv*, jclass, jobject /*parcel*/) {
    return 0;
}

void cdi_close(JNIEnv*, jclass, jlong /*fmq_reader*/) {}

jlong cdi_read_result_metadata(JNIEnv* env, jclass, jlong /*fmq_reader*/, jlong /*fmq_size*/) {
    jclass ex = env->FindClass("java/lang/UnsupportedOperationException");
    if (ex) {
        env->ThrowNew(ex, "CameraDeviceImpl FMQ result transport is not used by Artlet local service");
        env->DeleteLocalRef(ex);
    }
    return 0;
}

}  // namespace

bool register_camera_surface_and_device_jni(JNIEnv* env, std::string* error) {
    using capabilities::install;
    using capabilities::method;

    const JNINativeMethod su_methods[] = {
        method("nativeDetectSurfaceDataspace", "(Landroid/view/Surface;)I", su_detect_dataspace),
        method("nativeDetectSurfaceDimens", "(Landroid/view/Surface;[I)I", su_detect_dimens),
        method("nativeDetectSurfaceType", "(Landroid/view/Surface;)I", su_detect_type),
        method("nativeDetectSurfaceUsageFlags", "(Landroid/view/Surface;)J", su_detect_usage),
        method("nativeGetSurfaceId", "(Landroid/view/Surface;)J", su_get_surface_id),
        method("nativeGetSurfaceUniqueId", "(Landroid/view/Surface;)J", su_get_surface_unique_id),
    };
    if (!install(env, error, "android/hardware/camera2/utils/SurfaceUtils", su_methods)) {
        return false;
    }

    const JNINativeMethod cdi_methods[] = {
        method("nativeClose", "(J)V", cdi_close),
        method("nativeCreateFMQReader", "(Landroid/os/Parcel;)J", cdi_create_fmq_reader),
        method("nativeReadResultMetadata", "(JJ)J", cdi_read_result_metadata),
    };
    return install(env, error, "android/hardware/camera2/impl/CameraDeviceImpl", cdi_methods);
}

}  // namespace artlet::runtime::art::camera
