#include "runtime/opengl_jni.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "graphics/host_egl.hpp"
#include "graphics/host_gles_dispatch.hpp"
#include "graphics/host_surface_registry.hpp"
#include "graphics/host_surface_texture.hpp"

namespace artlet::runtime::art {
namespace {

using namespace artlet::gfx;

JNINativeMethod make_method(const char* name, const char* sig, void* fn) {
    return JNINativeMethod{const_cast<char*>(name), const_cast<char*>(sig), fn};
}

// Cached Java class/field/ctor references for EGL14 and EGL10 (EGLImpl).
struct EglJniRefs {
    jclass egl14_handle_cls = nullptr;
    jfieldID egl14_handle_fid = nullptr;
    jclass egl14_dpy_cls = nullptr;
    jmethodID egl14_dpy_ctor = nullptr;
    jclass egl14_cfg_cls = nullptr;
    jmethodID egl14_cfg_ctor = nullptr;
    jclass egl14_ctx_cls = nullptr;
    jmethodID egl14_ctx_ctor = nullptr;
    jclass egl14_surf_cls = nullptr;
    jmethodID egl14_surf_ctor = nullptr;
    jobject egl14_no_display = nullptr;
    jobject egl14_no_context = nullptr;
    jobject egl14_no_surface = nullptr;

    jclass egl10_dpy_cls = nullptr;
    jfieldID egl10_dpy_fid = nullptr;
    jclass egl10_cfg_cls = nullptr;
    jfieldID egl10_cfg_fid = nullptr;
    jmethodID egl10_cfg_ctor = nullptr;
    jclass egl10_ctx_cls = nullptr;
    jfieldID egl10_ctx_fid = nullptr;
    jclass egl10_surf_cls = nullptr;
    jfieldID egl10_surf_fid = nullptr;

    jclass surface_cls = nullptr;
    jfieldID surface_native_fid = nullptr;
    jfieldID surface_lock_fid = nullptr;
    jclass surface_texture_cls = nullptr;
    jfieldID st_native_fid = nullptr;
    jclass surface_holder_cls = nullptr;
    jmethodID sh_get_surface_mid = nullptr;
    jclass surface_view_cls = nullptr;
    jmethodID sv_get_holder_mid = nullptr;

    void* (*anw_from_surface)(JNIEnv*, jobject) = nullptr;
    void (*anw_release)(void*) = nullptr;
};

EglJniRefs g_egl_refs;

void* get_egl14_handle(JNIEnv* env, jobject obj) {
    if (!obj || !g_egl_refs.egl14_handle_fid) return nullptr;
    const jlong h = env->GetLongField(obj, g_egl_refs.egl14_handle_fid);
    return reinterpret_cast<void*>(static_cast<uintptr_t>(h));
}

jobject wrap_egl14_display(JNIEnv* env, EGLDisplay dpy) {
    if (!dpy && g_egl_refs.egl14_no_display) {
        return env->NewLocalRef(g_egl_refs.egl14_no_display);
    }
    if (!g_egl_refs.egl14_dpy_cls || !g_egl_refs.egl14_dpy_ctor) return nullptr;
    return env->NewObject(g_egl_refs.egl14_dpy_cls, g_egl_refs.egl14_dpy_ctor,
                          static_cast<jlong>(reinterpret_cast<uintptr_t>(dpy)));
}

jobject wrap_egl14_config(JNIEnv* env, EGLConfig cfg) {
    if (!g_egl_refs.egl14_cfg_cls || !g_egl_refs.egl14_cfg_ctor) return nullptr;
    return env->NewObject(g_egl_refs.egl14_cfg_cls, g_egl_refs.egl14_cfg_ctor,
                          static_cast<jlong>(reinterpret_cast<uintptr_t>(cfg)));
}

jobject wrap_egl14_context(JNIEnv* env, EGLContext ctx) {
    if (!ctx && g_egl_refs.egl14_no_context) {
        return env->NewLocalRef(g_egl_refs.egl14_no_context);
    }
    if (!g_egl_refs.egl14_ctx_cls || !g_egl_refs.egl14_ctx_ctor) return nullptr;
    return env->NewObject(g_egl_refs.egl14_ctx_cls, g_egl_refs.egl14_ctx_ctor,
                          static_cast<jlong>(reinterpret_cast<uintptr_t>(ctx)));
}

jobject wrap_egl14_surface(JNIEnv* env, EGLSurface surf) {
    if (!surf && g_egl_refs.egl14_no_surface) {
        return env->NewLocalRef(g_egl_refs.egl14_no_surface);
    }
    if (!g_egl_refs.egl14_surf_cls || !g_egl_refs.egl14_surf_ctor) return nullptr;
    return env->NewObject(g_egl_refs.egl14_surf_cls, g_egl_refs.egl14_surf_ctor,
                          static_cast<jlong>(reinterpret_cast<uintptr_t>(surf)));
}

void* get_egl10_display(JNIEnv* env, jobject obj) {
    if (!obj || !g_egl_refs.egl10_dpy_fid) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(env->GetLongField(obj, g_egl_refs.egl10_dpy_fid)));
}

void* get_egl10_config(JNIEnv* env, jobject obj) {
    if (!obj || !g_egl_refs.egl10_cfg_fid) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(env->GetLongField(obj, g_egl_refs.egl10_cfg_fid)));
}

void* get_egl10_context(JNIEnv* env, jobject obj) {
    if (!obj || !g_egl_refs.egl10_ctx_fid) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(env->GetLongField(obj, g_egl_refs.egl10_ctx_fid)));
}

void* get_egl10_surface(JNIEnv* env, jobject obj) {
    if (!obj || !g_egl_refs.egl10_surf_fid) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(env->GetLongField(obj, g_egl_refs.egl10_surf_fid)));
}

bool read_attrib_list(JNIEnv* env, jintArray arr, jint offset, std::vector<EGLint>* out) {
    out->clear();
    if (!arr) return true;
    const jsize len = env->GetArrayLength(arr);
    if (offset < 0 || offset > len) {
        jclass ex = env->FindClass("java/lang/IllegalArgumentException");
        if (ex) env->ThrowNew(ex, "offset < 0 or offset > length");
        return false;
    }
    const jsize rem = len - offset;
    if (rem == 0) {
        out->push_back(kEglNone);
        return true;
    }
    std::vector<EGLint> tmp(static_cast<size_t>(rem));
    env->GetIntArrayRegion(arr, offset, rem, tmp.data());
    out->reserve(tmp.size() + 1u);
    for (size_t i = 0; i < tmp.size();) {
        if (tmp[i] == kEglNone) {
            out->push_back(kEglNone);
            return true;
        }
        if (i + 1 >= tmp.size()) {
            jclass ex = env->FindClass("java/lang/IllegalArgumentException");
            if (ex) env->ThrowNew(ex, "attrib_list must be EGL_NONE-terminated key/value pairs");
            return false;
        }
        out->push_back(tmp[i]);
        out->push_back(tmp[i + 1]);
        i += 2;
    }
    out->push_back(kEglNone);
    return true;
}

void* extract_native_window_from_java(JNIEnv* env, jobject obj) {
    if (!env || !obj) return nullptr;
    if (g_egl_refs.surface_cls && env->IsInstanceOf(obj, g_egl_refs.surface_cls)) {
        // Surface.mNativeObject stores android::Surface*, which under multiple inheritance
        // (RefBase + ANativeWindow) can differ in pointer address from static_cast<ANativeWindow*>.
        // Always convert via libandroid_runtime's artlet_ANativeWindow_fromSurface so the
        // returned ANativeWindow* matches HostSurfaceRegistry's window map identically.
        if (g_egl_refs.anw_from_surface) {
            void* win = g_egl_refs.anw_from_surface(env, obj);
            if (env->ExceptionCheck()) env->ExceptionClear();
            if (win) {
                if (g_egl_refs.anw_release) g_egl_refs.anw_release(win);
                return win;
            }
        }
        const jlong ptr = env->GetLongField(obj, g_egl_refs.surface_native_fid);
        return reinterpret_cast<void*>(static_cast<uintptr_t>(ptr));
    }
    if (g_egl_refs.surface_texture_cls && env->IsInstanceOf(obj, g_egl_refs.surface_texture_cls)) {
        const jlong st_id = env->GetLongField(obj, g_egl_refs.st_native_fid);
        if (st_id <= 0) return nullptr;
        const uint64_t sid =
            HostSurfaceTextureRegistry::instance().producer_surface_id(static_cast<uint64_t>(st_id));
        return HostSurfaceRegistry::instance().get_window_for_surface(sid);
    }
    if (g_egl_refs.surface_view_cls && env->IsInstanceOf(obj, g_egl_refs.surface_view_cls) &&
        g_egl_refs.sv_get_holder_mid) {
        jobject holder = env->CallObjectMethod(obj, g_egl_refs.sv_get_holder_mid);
        if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
        void* w = extract_native_window_from_java(env, holder);
        if (holder) env->DeleteLocalRef(holder);
        return w;
    }
    if (g_egl_refs.surface_holder_cls && env->IsInstanceOf(obj, g_egl_refs.surface_holder_cls) &&
        g_egl_refs.sh_get_surface_mid) {
        jobject surf = env->CallObjectMethod(obj, g_egl_refs.sh_get_surface_mid);
        if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
        void* w = extract_native_window_from_java(env, surf);
        if (surf) env->DeleteLocalRef(surf);
        return w;
    }
    return nullptr;
}

// ---- android.opengl.EGL14 native implementations ----

void egl14_native_class_init(JNIEnv*, jclass) {}

jint egl14_get_error(JNIEnv*, jclass) {
    return static_cast<jint>(HostEglLayer::instance().egl_get_error());
}

jobject egl14_get_display_i(JNIEnv* env, jclass, jint display_id) {
    EGLDisplay dpy = HostEglLayer::instance().egl_get_display(
        reinterpret_cast<EGLNativeDisplayType>(static_cast<intptr_t>(display_id)));
    return wrap_egl14_display(env, dpy);
}

jobject egl14_get_display_j(JNIEnv* env, jclass, jlong display_id) {
    EGLDisplay dpy = HostEglLayer::instance().egl_get_display(
        reinterpret_cast<EGLNativeDisplayType>(static_cast<intptr_t>(display_id)));
    return wrap_egl14_display(env, dpy);
}

jboolean egl14_initialize(JNIEnv* env,
                          jclass,
                          jobject dpy_obj,
                          jintArray major_arr,
                          jint major_off,
                          jintArray minor_arr,
                          jint minor_off) {
    EGLint maj = 0, min = 0;
    const EGLBoolean ok =
        HostEglLayer::instance().egl_initialize(get_egl14_handle(env, dpy_obj), &maj, &min);
    if (ok) {
        if (major_arr && major_off >= 0 && major_off < env->GetArrayLength(major_arr)) {
            jint v = static_cast<jint>(maj);
            env->SetIntArrayRegion(major_arr, major_off, 1, &v);
        }
        if (minor_arr && minor_off >= 0 && minor_off < env->GetArrayLength(minor_arr)) {
            jint v = static_cast<jint>(min);
            env->SetIntArrayRegion(minor_arr, minor_off, 1, &v);
        }
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_terminate(JNIEnv* env, jclass, jobject dpy_obj) {
    return HostEglLayer::instance().egl_terminate(get_egl14_handle(env, dpy_obj)) ? JNI_TRUE
                                                                                  : JNI_FALSE;
}

jstring egl14_query_string(JNIEnv* env, jclass, jobject dpy_obj, jint name) {
    const char* s =
        HostEglLayer::instance().egl_query_string(get_egl14_handle(env, dpy_obj), name);
    return s ? env->NewStringUTF(s) : nullptr;
}

jboolean egl14_get_configs(JNIEnv* env,
                           jclass,
                           jobject dpy_obj,
                           jobjectArray configs_arr,
                           jint configs_off,
                           jint config_size,
                           jintArray num_cfg_arr,
                           jint num_cfg_off) {
    std::vector<EGLConfig> cfgs;
    EGLConfig dummy_cfg = nullptr;
    EGLConfig* cfg_ptr = nullptr;
    if (configs_arr) {
        const jsize len = env->GetArrayLength(configs_arr);
        if (configs_off < 0 || config_size < 0 || configs_off + config_size > len) {
            return JNI_FALSE;
        }
        if (config_size > 0) {
            cfgs.resize(static_cast<size_t>(config_size), nullptr);
            cfg_ptr = cfgs.data();
        } else {
            // Pass a non-null sentinel pointer with size 0 so EGL reports 0 written configs
            // rather than switching into configs==NULL total-count query mode.
            cfg_ptr = &dummy_cfg;
        }
    }
    EGLint num = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_get_configs(
        get_egl14_handle(env, dpy_obj), cfg_ptr, config_size, &num);
    if (ok) {
        if (configs_arr) {
            const EGLint copy_n = std::min<EGLint>(num, static_cast<EGLint>(cfgs.size()));
            for (EGLint i = 0; i < copy_n; ++i) {
                jobject obj = wrap_egl14_config(env, cfgs[static_cast<size_t>(i)]);
                env->SetObjectArrayElement(configs_arr, configs_off + i, obj);
                if (obj) env->DeleteLocalRef(obj);
            }
        }
        if (num_cfg_arr && num_cfg_off >= 0 && num_cfg_off < env->GetArrayLength(num_cfg_arr)) {
            jint v = static_cast<jint>(num);
            env->SetIntArrayRegion(num_cfg_arr, num_cfg_off, 1, &v);
        }
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_choose_config(JNIEnv* env,
                             jclass,
                             jobject dpy_obj,
                             jintArray attrib_arr,
                             jint attrib_off,
                             jobjectArray configs_arr,
                             jint configs_off,
                             jint config_size,
                             jintArray num_cfg_arr,
                             jint num_cfg_off) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attrib_arr, attrib_off, &attribs)) return JNI_FALSE;
    std::vector<EGLConfig> cfgs;
    EGLConfig dummy_cfg = nullptr;
    EGLConfig* cfg_ptr = nullptr;
    if (configs_arr) {
        const jsize len = env->GetArrayLength(configs_arr);
        if (configs_off < 0 || config_size < 0 || configs_off + config_size > len) {
            return JNI_FALSE;
        }
        if (config_size > 0) {
            cfgs.resize(static_cast<size_t>(config_size), nullptr);
            cfg_ptr = cfgs.data();
        } else {
            cfg_ptr = &dummy_cfg;
        }
    }
    EGLint num = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_choose_config(
        get_egl14_handle(env, dpy_obj), attribs.empty() ? nullptr : attribs.data(),
        cfg_ptr, config_size, &num);
    if (ok) {
        if (configs_arr) {
            const EGLint copy_n = std::min<EGLint>(num, static_cast<EGLint>(cfgs.size()));
            for (EGLint i = 0; i < copy_n; ++i) {
                jobject obj = wrap_egl14_config(env, cfgs[static_cast<size_t>(i)]);
                env->SetObjectArrayElement(configs_arr, configs_off + i, obj);
                if (obj) env->DeleteLocalRef(obj);
            }
        }
        if (num_cfg_arr && num_cfg_off >= 0 && num_cfg_off < env->GetArrayLength(num_cfg_arr)) {
            jint v = static_cast<jint>(num);
            env->SetIntArrayRegion(num_cfg_arr, num_cfg_off, 1, &v);
        }
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_get_config_attrib(JNIEnv* env,
                                 jclass,
                                 jobject dpy_obj,
                                 jobject cfg_obj,
                                 jint attr,
                                 jintArray val_arr,
                                 jint off) {
    if (!val_arr || off < 0 || off >= env->GetArrayLength(val_arr)) return JNI_FALSE;
    EGLint val = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_get_config_attrib(
        get_egl14_handle(env, dpy_obj), get_egl14_handle(env, cfg_obj), attr, &val);
    if (ok) {
        jint jv = static_cast<jint>(val);
        env->SetIntArrayRegion(val_arr, off, 1, &jv);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jobject egl14_create_window_surface(JNIEnv* env,
                                    jclass,
                                    jobject dpy_obj,
                                    jobject cfg_obj,
                                    jobject win_obj,
                                    jintArray attrib_arr,
                                    jint off) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attrib_arr, off, &attribs)) return nullptr;
    void* win = extract_native_window_from_java(env, win_obj);
    EGLSurface s = HostEglLayer::instance().egl_create_window_surface(
        get_egl14_handle(env, dpy_obj), get_egl14_handle(env, cfg_obj), win,
        attribs.empty() ? nullptr : attribs.data());
    return wrap_egl14_surface(env, s);
}

jobject egl14_create_pbuffer_surface(JNIEnv* env,
                                     jclass,
                                     jobject dpy_obj,
                                     jobject cfg_obj,
                                     jintArray attrib_arr,
                                     jint off) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attrib_arr, off, &attribs)) return nullptr;
    EGLSurface s = HostEglLayer::instance().egl_create_pbuffer_surface(
        get_egl14_handle(env, dpy_obj), get_egl14_handle(env, cfg_obj),
        attribs.empty() ? nullptr : attribs.data());
    return wrap_egl14_surface(env, s);
}

jobject egl14_create_pixmap_unsupported(JNIEnv* env, jclass, jobject, jobject, jint, jintArray, jint) {
    return wrap_egl14_surface(env, nullptr);
}

jobject egl14_create_pbuffer_client_unsupported_i(JNIEnv* env, jclass, jobject, jint, jint, jobject, jintArray, jint) {
    return wrap_egl14_surface(env, nullptr);
}

jobject egl14_create_pbuffer_client_unsupported_j(JNIEnv* env, jclass, jobject, jint, jlong, jobject, jintArray, jint) {
    return wrap_egl14_surface(env, nullptr);
}

jboolean egl14_destroy_surface(JNIEnv* env, jclass, jobject dpy_obj, jobject surf_obj) {
    return HostEglLayer::instance().egl_destroy_surface(
               get_egl14_handle(env, dpy_obj), get_egl14_handle(env, surf_obj))
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean egl14_query_surface(JNIEnv* env,
                             jclass,
                             jobject dpy_obj,
                             jobject surf_obj,
                             jint attr,
                             jintArray val_arr,
                             jint off) {
    if (!val_arr || off < 0 || off >= env->GetArrayLength(val_arr)) return JNI_FALSE;
    EGLint val = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_query_surface(
        get_egl14_handle(env, dpy_obj), get_egl14_handle(env, surf_obj), attr, &val);
    if (ok) {
        jint jv = static_cast<jint>(val);
        env->SetIntArrayRegion(val_arr, off, 1, &jv);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_bind_api(JNIEnv*, jclass, jint api) {
    return HostEglLayer::instance().egl_bind_api(static_cast<EGLenum>(api)) ? JNI_TRUE : JNI_FALSE;
}

jint egl14_query_api(JNIEnv*, jclass) {
    return static_cast<jint>(HostEglLayer::instance().egl_query_api());
}

jboolean egl14_wait_client(JNIEnv*, jclass) {
    return HostEglLayer::instance().egl_wait_client() ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_release_thread(JNIEnv*, jclass) {
    return HostEglLayer::instance().egl_release_thread() ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_surface_attrib(JNIEnv* env, jclass, jobject dpy, jobject surf, jint attr, jint val) {
    return HostEglLayer::instance().egl_surface_attrib(
               get_egl14_handle(env, dpy), get_egl14_handle(env, surf), attr, val)
               ? JNI_TRUE
               : JNI_FALSE;
}

template<bool Bind>
jboolean egl14_tex_image(JNIEnv* env, jclass, jobject dpy, jobject surf, jint buffer) {
    return HostEglLayer::instance().egl_tex_image(
            get_egl14_handle(env, dpy), get_egl14_handle(env, surf), buffer, Bind) ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_swap_interval(JNIEnv* env, jclass, jobject dpy, jint interval) {
    return HostEglLayer::instance().egl_swap_interval(get_egl14_handle(env, dpy), interval)
               ? JNI_TRUE
               : JNI_FALSE;
}

jobject egl14_create_context(JNIEnv* env,
                             jclass,
                             jobject dpy_obj,
                             jobject cfg_obj,
                             jobject share_obj,
                             jintArray attrib_arr,
                             jint off) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attrib_arr, off, &attribs)) return nullptr;
    EGLContext ctx = HostEglLayer::instance().egl_create_context(
        get_egl14_handle(env, dpy_obj), get_egl14_handle(env, cfg_obj),
        get_egl14_handle(env, share_obj), attribs.empty() ? nullptr : attribs.data());
    return wrap_egl14_context(env, ctx);
}

jboolean egl14_destroy_context(JNIEnv* env, jclass, jobject dpy_obj, jobject ctx_obj) {
    return HostEglLayer::instance().egl_destroy_context(
               get_egl14_handle(env, dpy_obj), get_egl14_handle(env, ctx_obj))
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean egl14_make_current(JNIEnv* env,
                            jclass,
                            jobject dpy_obj,
                            jobject draw_obj,
                            jobject read_obj,
                            jobject ctx_obj) {
    return HostEglLayer::instance().egl_make_current(
               get_egl14_handle(env, dpy_obj), get_egl14_handle(env, draw_obj),
               get_egl14_handle(env, read_obj), get_egl14_handle(env, ctx_obj))
               ? JNI_TRUE
               : JNI_FALSE;
}

jobject egl14_get_current_context(JNIEnv* env, jclass) {
    return wrap_egl14_context(env, HostEglLayer::instance().egl_get_current_context());
}

jobject egl14_get_current_surface(JNIEnv* env, jclass, jint readdraw) {
    return wrap_egl14_surface(env, HostEglLayer::instance().egl_get_current_surface(readdraw));
}

jobject egl14_get_current_display(JNIEnv* env, jclass) {
    return wrap_egl14_display(env, HostEglLayer::instance().egl_get_current_display());
}

jboolean egl14_query_context(JNIEnv* env,
                             jclass,
                             jobject dpy_obj,
                             jobject ctx_obj,
                             jint attr,
                             jintArray val_arr,
                             jint off) {
    if (!val_arr || off < 0 || off >= env->GetArrayLength(val_arr)) return JNI_FALSE;
    EGLint val = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_query_context(
        get_egl14_handle(env, dpy_obj), get_egl14_handle(env, ctx_obj), attr, &val);
    if (ok) {
        jint jv = static_cast<jint>(val);
        env->SetIntArrayRegion(val_arr, off, 1, &jv);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_wait_gl(JNIEnv*, jclass) {
    return HostEglLayer::instance().egl_wait_gl() ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_wait_native(JNIEnv*, jclass, jint engine) {
    return HostEglLayer::instance().egl_wait_native(engine) ? JNI_TRUE : JNI_FALSE;
}

jboolean egl14_swap_buffers(JNIEnv* env, jclass, jobject dpy_obj, jobject surf_obj) {
    return HostEglLayer::instance().egl_swap_buffers(
               get_egl14_handle(env, dpy_obj), get_egl14_handle(env, surf_obj))
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean egl14_copy_buffers(JNIEnv*, jclass, jobject, jobject, jint) { return JNI_FALSE; }

// ---- android.opengl.EGLExt ----

jboolean eglext_presentation_time(JNIEnv* env, jclass, jobject dpy_obj, jobject surf_obj, jlong time_ns) {
    return HostEglLayer::instance().egl_presentation_time_android(
               get_egl14_handle(env, dpy_obj), get_egl14_handle(env, surf_obj),
               static_cast<int64_t>(time_ns))
               ? JNI_TRUE
               : JNI_FALSE;
}

jlong eglext_get_native_client_buffer(JNIEnv* env, jclass, jobject buffer) {
    if (!buffer) return 0;
    auto cls = env->GetObjectClass(buffer);
    auto field = env->GetFieldID(cls, "mNativeObject", "J");
    env->DeleteLocalRef(cls);
    if (!field) return 0;
    auto* native = reinterpret_cast<void*>(env->GetLongField(buffer, field));
    return reinterpret_cast<jlong>(artlet_eglGetNativeClientBufferANDROID(native));
}

jint eglext_dup_native_fence_fd(JNIEnv* env, jclass, jobject dpy, jobject sync) {
    return artlet_eglDupNativeFenceFDANDROID(get_egl14_handle(env, dpy), get_egl14_handle(env, sync));
}

// ---- com.google.android.gles_jni.EGLImpl (EGL10 / GLSurfaceView) ----

jboolean egl10_initialize(JNIEnv* env, jobject, jobject dpy, jintArray major_minor) {
    EGLint maj = 0, min = 0;
    const EGLBoolean ok =
        HostEglLayer::instance().egl_initialize(get_egl10_display(env, dpy), &maj, &min);
    if (ok && major_minor && env->GetArrayLength(major_minor) >= 2) {
        jint v[2] = {static_cast<jint>(maj), static_cast<jint>(min)};
        env->SetIntArrayRegion(major_minor, 0, 2, v);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl10_query_context(JNIEnv* env, jobject, jobject dpy, jobject ctx, jint attr, jintArray val_arr) {
    if (!val_arr || env->GetArrayLength(val_arr) < 1) return JNI_FALSE;
    EGLint val = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_query_context(
        get_egl10_display(env, dpy), get_egl10_context(env, ctx), attr, &val);
    if (ok) {
        jint v = static_cast<jint>(val);
        env->SetIntArrayRegion(val_arr, 0, 1, &v);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl10_query_surface(JNIEnv* env, jobject, jobject dpy, jobject surf, jint attr, jintArray val_arr) {
    if (!val_arr || env->GetArrayLength(val_arr) < 1) return JNI_FALSE;
    EGLint val = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_query_surface(
        get_egl10_display(env, dpy), get_egl10_surface(env, surf), attr, &val);
    if (ok) {
        jint v = static_cast<jint>(val);
        env->SetIntArrayRegion(val_arr, 0, 1, &v);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl10_release_thread(JNIEnv*, jobject) {
    return HostEglLayer::instance().egl_release_thread() ? JNI_TRUE : JNI_FALSE;
}

jboolean egl10_choose_config(JNIEnv* env,
                             jobject,
                             jobject dpy,
                             jintArray attrib_list,
                             jobjectArray configs_arr,
                             jint config_size,
                             jintArray num_config) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attrib_list, 0, &attribs)) return JNI_FALSE;
    std::vector<EGLConfig> cfgs;
    EGLConfig dummy_cfg = nullptr;
    EGLConfig* cfg_ptr = nullptr;
    if (configs_arr) {
        if (config_size < 0) return JNI_FALSE;
        const jint cap = std::min<jint>(config_size, env->GetArrayLength(configs_arr));
        if (cap > 0) {
            cfgs.resize(static_cast<size_t>(cap), nullptr);
            cfg_ptr = cfgs.data();
        } else {
            cfg_ptr = &dummy_cfg;
        }
    }
    EGLint num = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_choose_config(
        get_egl10_display(env, dpy), attribs.empty() ? nullptr : attribs.data(),
        cfg_ptr, static_cast<EGLint>(cfgs.size()), &num);
    if (ok) {
        if (configs_arr && g_egl_refs.egl10_cfg_cls && g_egl_refs.egl10_cfg_ctor) {
            const EGLint copy_n = std::min<EGLint>(num, static_cast<EGLint>(cfgs.size()));
            for (EGLint i = 0; i < copy_n; ++i) {
                jobject obj = env->NewObject(
                    g_egl_refs.egl10_cfg_cls, g_egl_refs.egl10_cfg_ctor,
                    static_cast<jlong>(reinterpret_cast<uintptr_t>(cfgs[static_cast<size_t>(i)])));
                env->SetObjectArrayElement(configs_arr, i, obj);
                if (obj) env->DeleteLocalRef(obj);
            }
        }
        if (num_config && env->GetArrayLength(num_config) >= 1) {
            jint v = static_cast<jint>(num);
            env->SetIntArrayRegion(num_config, 0, 1, &v);
        }
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl10_get_config_attrib(JNIEnv* env, jobject, jobject dpy, jobject cfg, jint attr, jintArray val_arr) {
    if (!val_arr || env->GetArrayLength(val_arr) < 1) return JNI_FALSE;
    EGLint val = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_get_config_attrib(
        get_egl10_display(env, dpy), get_egl10_config(env, cfg), attr, &val);
    if (ok) {
        jint v = static_cast<jint>(val);
        env->SetIntArrayRegion(val_arr, 0, 1, &v);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jboolean egl10_get_configs(JNIEnv* env,
                           jobject,
                           jobject dpy,
                           jobjectArray configs_arr,
                           jint config_size,
                           jintArray num_config) {
    std::vector<EGLConfig> cfgs;
    EGLConfig dummy_cfg = nullptr;
    EGLConfig* cfg_ptr = nullptr;
    if (configs_arr) {
        if (config_size < 0) return JNI_FALSE;
        const jint cap = std::min<jint>(config_size, env->GetArrayLength(configs_arr));
        if (cap > 0) {
            cfgs.resize(static_cast<size_t>(cap), nullptr);
            cfg_ptr = cfgs.data();
        } else {
            cfg_ptr = &dummy_cfg;
        }
    }
    EGLint num = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_get_configs(
        get_egl10_display(env, dpy), cfg_ptr, static_cast<EGLint>(cfgs.size()), &num);
    if (ok) {
        if (configs_arr && g_egl_refs.egl10_cfg_cls && g_egl_refs.egl10_cfg_ctor) {
            const EGLint copy_n = std::min<EGLint>(num, static_cast<EGLint>(cfgs.size()));
            for (EGLint i = 0; i < copy_n; ++i) {
                jobject obj = env->NewObject(
                    g_egl_refs.egl10_cfg_cls, g_egl_refs.egl10_cfg_ctor,
                    static_cast<jlong>(reinterpret_cast<uintptr_t>(cfgs[static_cast<size_t>(i)])));
                env->SetObjectArrayElement(configs_arr, i, obj);
                if (obj) env->DeleteLocalRef(obj);
            }
        }
        if (num_config && env->GetArrayLength(num_config) >= 1) {
            jint v = static_cast<jint>(num);
            env->SetIntArrayRegion(num_config, 0, 1, &v);
        }
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

jint egl10_get_error(JNIEnv*, jobject) {
    return static_cast<jint>(HostEglLayer::instance().egl_get_error());
}

jboolean egl10_destroy_context(JNIEnv* env, jobject, jobject dpy, jobject ctx) {
    return HostEglLayer::instance().egl_destroy_context(
               get_egl10_display(env, dpy), get_egl10_context(env, ctx))
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean egl10_destroy_surface(JNIEnv* env, jobject, jobject dpy, jobject surf) {
    return HostEglLayer::instance().egl_destroy_surface(
               get_egl10_display(env, dpy), get_egl10_surface(env, surf))
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean egl10_make_current(JNIEnv* env, jobject, jobject dpy, jobject draw, jobject read, jobject ctx) {
    return HostEglLayer::instance().egl_make_current(
               get_egl10_display(env, dpy), get_egl10_surface(env, draw),
               get_egl10_surface(env, read), get_egl10_context(env, ctx))
               ? JNI_TRUE
               : JNI_FALSE;
}

jstring egl10_query_string(JNIEnv* env, jobject, jobject dpy, jint name) {
    const char* s = HostEglLayer::instance().egl_query_string(get_egl10_display(env, dpy), name);
    return s ? env->NewStringUTF(s) : nullptr;
}

jboolean egl10_swap_buffers(JNIEnv* env, jobject, jobject dpy, jobject surf) {
    return HostEglLayer::instance().egl_swap_buffers(
               get_egl10_display(env, dpy), get_egl10_surface(env, surf))
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean egl10_terminate(JNIEnv* env, jobject, jobject dpy) {
    return HostEglLayer::instance().egl_terminate(get_egl10_display(env, dpy)) ? JNI_TRUE
                                                                               : JNI_FALSE;
}

jboolean egl10_copy_buffers(JNIEnv*, jobject, jobject, jobject, jobject) { return JNI_FALSE; }
jboolean egl10_wait_gl(JNIEnv*, jobject) {
    return HostEglLayer::instance().egl_wait_gl() ? JNI_TRUE : JNI_FALSE;
}
jboolean egl10_wait_native(JNIEnv*, jobject, jint engine, jobject) {
    return HostEglLayer::instance().egl_wait_native(engine) ? JNI_TRUE : JNI_FALSE;
}

jint egl10_get_init_count(JNIEnv* env, jclass, jobject dpy) {
    return static_cast<jint>(HostEglLayer::instance().get_init_count(get_egl10_display(env, dpy)));
}

jlong egl10_create_context(JNIEnv* env, jobject, jobject dpy, jobject cfg, jobject share, jintArray attribs_arr) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attribs_arr, 0, &attribs)) return 0;
    EGLContext ctx = HostEglLayer::instance().egl_create_context(
        get_egl10_display(env, dpy), get_egl10_config(env, cfg), get_egl10_context(env, share),
        attribs.empty() ? nullptr : attribs.data());
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(ctx));
}

jlong egl10_create_pbuffer_surface(JNIEnv* env, jobject, jobject dpy, jobject cfg, jintArray attribs_arr) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attribs_arr, 0, &attribs)) return 0;
    EGLSurface s = HostEglLayer::instance().egl_create_pbuffer_surface(
        get_egl10_display(env, dpy), get_egl10_config(env, cfg),
        attribs.empty() ? nullptr : attribs.data());
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(s));
}

void egl10_create_pixmap_surface(JNIEnv*, jobject, jobject, jobject, jobject, jobject, jintArray) {}

jlong egl10_create_window_surface(JNIEnv* env, jobject, jobject dpy, jobject cfg, jobject win_obj, jintArray attribs_arr) {
    std::vector<EGLint> attribs;
    if (!read_attrib_list(env, attribs_arr, 0, &attribs)) return 0;
    void* win = extract_native_window_from_java(env, win_obj);
    EGLSurface s = HostEglLayer::instance().egl_create_window_surface(
        get_egl10_display(env, dpy), get_egl10_config(env, cfg), win,
        attribs.empty() ? nullptr : attribs.data());
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(s));
}

jlong egl10_get_display(JNIEnv*, jobject, jobject /*native_display*/) {
    // EGL10.EGL_DEFAULT_DISPLAY is `new Object()`, which maps to EGL_DEFAULT_DISPLAY (nullptr).
    EGLDisplay dpy = HostEglLayer::instance().egl_get_display(nullptr);
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(dpy));
}

jlong egl10_get_current_context(JNIEnv*, jobject) {
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(
        HostEglLayer::instance().egl_get_current_context()));
}

jlong egl10_get_current_display(JNIEnv*, jobject) {
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(
        HostEglLayer::instance().egl_get_current_display()));
}

jlong egl10_get_current_surface(JNIEnv*, jobject, jint readdraw) {
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(
        HostEglLayer::instance().egl_get_current_surface(readdraw)));
}

// ---- GLImpl minimal class init + core GL10 forwarding ----

void glimpl_native_class_init(JNIEnv*, jclass) {}

void glimpl_glClearColor(JNIEnv*, jobject, jfloat r, jfloat g, jfloat b, jfloat a) {
    if (auto fn = reinterpret_cast<void (*)(GLfloat, GLfloat, GLfloat, GLfloat)>(
            HostGlesDispatch::instance().resolve_proc("glClearColor"))) {
        fn(r, g, b, a);
    }
}

void glimpl_glClear(JNIEnv*, jobject, jint mask) {
    if (auto fn = reinterpret_cast<void (*)(GLbitfield)>(
            HostGlesDispatch::instance().resolve_proc("glClear"))) {
        fn(static_cast<GLbitfield>(mask));
    }
}

void glimpl_glViewport(JNIEnv*, jobject, jint x, jint y, jint w, jint h) {
    if (auto fn = reinterpret_cast<void (*)(GLint, GLint, GLsizei, GLsizei)>(
            HostGlesDispatch::instance().resolve_proc("glViewport"))) {
        fn(x, y, w, h);
    }
}

jint glimpl_glGetError(JNIEnv*, jobject) {
    if (auto fn = HostGlesDispatch::instance().core().getError) {
        return static_cast<jint>(fn());
    }
    return 0;
}

jstring glimpl_glGetString(JNIEnv* env, jobject, jint name) {
    if (auto fn = reinterpret_cast<const GLubyte* (*)(GLenum)>(
            HostGlesDispatch::instance().resolve_proc("glGetString"))) {
        const char* s = reinterpret_cast<const char*>(fn(static_cast<GLenum>(name)));
        return s ? env->NewStringUTF(s) : nullptr;
    }
    return nullptr;
}

void glimpl_glFlush(JNIEnv*, jobject) {
    if (auto fn = HostGlesDispatch::instance().core().flush) fn();
}

void glimpl_glFinish(JNIEnv*, jobject) {
    if (auto fn = HostGlesDispatch::instance().core().finish) fn();
}

// ---- android.opengl.GLUtils ----

bool extract_bitmap_rgba(JNIEnv* env, jobject bitmap, int32_t* out_w, int32_t* out_h,
                         std::vector<uint8_t>* out_rgba) {
    if (!env || !bitmap) return false;
    jclass bmp_cls = env->GetObjectClass(bitmap);
    if (!bmp_cls) return false;
    jmethodID get_w = env->GetMethodID(bmp_cls, "getWidth", "()I");
    jmethodID get_h = env->GetMethodID(bmp_cls, "getHeight", "()I");
    jmethodID get_pixels = env->GetMethodID(bmp_cls, "getPixels", "([IIIIIII)V");
    env->DeleteLocalRef(bmp_cls);
    if (!get_w || !get_h || !get_pixels || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    const jint w = env->CallIntMethod(bitmap, get_w);
    const jint h = env->CallIntMethod(bitmap, get_h);
    if (env->ExceptionCheck() || w <= 0 || h <= 0) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    jintArray pixels = env->NewIntArray(w * h);
    if (!pixels) return false;
    env->CallVoidMethod(bitmap, get_pixels, pixels, 0, w, 0, 0, w, h);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        env->DeleteLocalRef(pixels);
        return false;
    }
    std::vector<jint> argb(static_cast<size_t>(w) * static_cast<size_t>(h));
    env->GetIntArrayRegion(pixels, 0, w * h, argb.data());
    env->DeleteLocalRef(pixels);

    out_rgba->resize(argb.size() * 4u);
    uint8_t* dst = out_rgba->data();
    for (size_t i = 0; i < argb.size(); ++i) {
        const uint32_t c = static_cast<uint32_t>(argb[i]);
        dst[i * 4 + 0] = static_cast<uint8_t>((c >> 16) & 0xFFu);
        dst[i * 4 + 1] = static_cast<uint8_t>((c >> 8) & 0xFFu);
        dst[i * 4 + 2] = static_cast<uint8_t>(c & 0xFFu);
        dst[i * 4 + 3] = static_cast<uint8_t>((c >> 24) & 0xFFu);
    }
    *out_w = w;
    *out_h = h;
    return true;
}

jint glutils_get_internal_format(JNIEnv*, jclass, jobject /*bitmap*/) {
    return static_cast<jint>(kGlRgba);
}

jint glutils_get_type(JNIEnv*, jclass, jobject /*bitmap*/) {
    return static_cast<jint>(kGlUnsignedByte);
}

jint glutils_tex_image_2d(JNIEnv* env,
                          jclass,
                          jint target,
                          jint level,
                          jint /*internalformat*/,
                          jobject bitmap,
                          jint /*type*/,
                          jint border) {
    int32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
    if (!extract_bitmap_rgba(env, bitmap, &w, &h, &rgba)) return -1;
    const auto& gl = HostGlesDispatch::instance().core();
    if (!gl.texImage2D) return -1;
    gl.texImage2D(static_cast<GLenum>(target), level, static_cast<GLint>(kGlRgba), w, h, border,
                  kGlRgba, kGlUnsignedByte, rgba.data());
    return 0;
}

jint glutils_tex_sub_image_2d(JNIEnv* env,
                              jclass,
                              jint target,
                              jint level,
                              jint xoffset,
                              jint yoffset,
                              jobject bitmap,
                              jint /*format*/,
                              jint /*type*/) {
    int32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
    if (!extract_bitmap_rgba(env, bitmap, &w, &h, &rgba)) return -1;
    const auto& gl = HostGlesDispatch::instance().core();
    if (!gl.texSubImage2D) return -1;
    gl.texSubImage2D(static_cast<GLenum>(target), level, xoffset, yoffset, w, h, kGlRgba,
                     kGlUnsignedByte, rgba.data());
    return 0;
}

bool cache_egl_refs(JNIEnv* env) {
    auto cache_cls = [&](const char* name, jclass* out) {
        jclass local = env->FindClass(name);
        if (!local) {
            env->ExceptionClear();
            return;
        }
        *out = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
    };

    cache_cls("android/opengl/EGLObjectHandle", &g_egl_refs.egl14_handle_cls);
    cache_cls("android/opengl/EGLDisplay", &g_egl_refs.egl14_dpy_cls);
    cache_cls("android/opengl/EGLConfig", &g_egl_refs.egl14_cfg_cls);
    cache_cls("android/opengl/EGLContext", &g_egl_refs.egl14_ctx_cls);
    cache_cls("android/opengl/EGLSurface", &g_egl_refs.egl14_surf_cls);
    cache_cls("com/google/android/gles_jni/EGLDisplayImpl", &g_egl_refs.egl10_dpy_cls);
    cache_cls("com/google/android/gles_jni/EGLConfigImpl", &g_egl_refs.egl10_cfg_cls);
    cache_cls("com/google/android/gles_jni/EGLContextImpl", &g_egl_refs.egl10_ctx_cls);
    cache_cls("com/google/android/gles_jni/EGLSurfaceImpl", &g_egl_refs.egl10_surf_cls);
    cache_cls("android/view/Surface", &g_egl_refs.surface_cls);
    cache_cls("android/graphics/SurfaceTexture", &g_egl_refs.surface_texture_cls);
    cache_cls("android/view/SurfaceHolder", &g_egl_refs.surface_holder_cls);
    cache_cls("android/view/SurfaceView", &g_egl_refs.surface_view_cls);

    auto safe_fid = [&](jclass cls, const char* name, const char* sig) -> jfieldID {
        if (!cls) return nullptr;
        jfieldID fid = env->GetFieldID(cls, name, sig);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return nullptr;
        }
        return fid;
    };
    auto safe_mid = [&](jclass cls, const char* name, const char* sig) -> jmethodID {
        if (!cls) return nullptr;
        jmethodID mid = env->GetMethodID(cls, name, sig);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return nullptr;
        }
        return mid;
    };

    g_egl_refs.egl14_handle_fid = safe_fid(g_egl_refs.egl14_handle_cls, "mHandle", "J");
    g_egl_refs.egl14_dpy_ctor = safe_mid(g_egl_refs.egl14_dpy_cls, "<init>", "(J)V");
    g_egl_refs.egl14_cfg_ctor = safe_mid(g_egl_refs.egl14_cfg_cls, "<init>", "(J)V");
    g_egl_refs.egl14_ctx_ctor = safe_mid(g_egl_refs.egl14_ctx_cls, "<init>", "(J)V");
    g_egl_refs.egl14_surf_ctor = safe_mid(g_egl_refs.egl14_surf_cls, "<init>", "(J)V");
    g_egl_refs.egl10_dpy_fid = safe_fid(g_egl_refs.egl10_dpy_cls, "mEGLDisplay", "J");
    g_egl_refs.egl10_cfg_fid = safe_fid(g_egl_refs.egl10_cfg_cls, "mEGLConfig", "J");
    g_egl_refs.egl10_cfg_ctor = safe_mid(g_egl_refs.egl10_cfg_cls, "<init>", "(J)V");
    g_egl_refs.egl10_ctx_fid = safe_fid(g_egl_refs.egl10_ctx_cls, "mEGLContext", "J");
    g_egl_refs.egl10_surf_fid = safe_fid(g_egl_refs.egl10_surf_cls, "mEGLSurface", "J");
    g_egl_refs.surface_native_fid = safe_fid(g_egl_refs.surface_cls, "mNativeObject", "J");
    g_egl_refs.surface_lock_fid =
        safe_fid(g_egl_refs.surface_cls, "mLock", "Ljava/lang/Object;");
    g_egl_refs.st_native_fid = safe_fid(g_egl_refs.surface_texture_cls, "mSurfaceTexture", "J");
    g_egl_refs.sh_get_surface_mid =
        safe_mid(g_egl_refs.surface_holder_cls, "getSurface", "()Landroid/view/Surface;");
    g_egl_refs.sv_get_holder_mid =
        safe_mid(g_egl_refs.surface_view_cls, "getHolder", "()Landroid/view/SurfaceHolder;");

    if (jclass egl14_cls = env->FindClass("android/opengl/EGL14")) {
        auto cache_static_obj = [&](const char* field, const char* sig, jobject* out) {
            jfieldID fid = env->GetStaticFieldID(egl14_cls, field, sig);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return;
            }
            if (!fid) return;
            jobject local = env->GetStaticObjectField(egl14_cls, fid);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                return;
            }
            if (local) {
                *out = env->NewGlobalRef(local);
                env->DeleteLocalRef(local);
            }
        };
        cache_static_obj("EGL_NO_DISPLAY", "Landroid/opengl/EGLDisplay;",
                         &g_egl_refs.egl14_no_display);
        cache_static_obj("EGL_NO_CONTEXT", "Landroid/opengl/EGLContext;",
                         &g_egl_refs.egl14_no_context);
        cache_static_obj("EGL_NO_SURFACE", "Landroid/opengl/EGLSurface;",
                         &g_egl_refs.egl14_no_surface);
        env->DeleteLocalRef(egl14_cls);
    } else {
        env->ExceptionClear();
    }
    return true;
}

bool register_egl14(JNIEnv* env) {
    jclass cls = env->FindClass("android/opengl/EGL14");
    if (!cls) {
        env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_method("_nativeClassInit", "()V", reinterpret_cast<void*>(&egl14_native_class_init)),
        make_method("eglGetError", "()I", reinterpret_cast<void*>(&egl14_get_error)),
        make_method("eglGetDisplay", "(I)Landroid/opengl/EGLDisplay;",
                    reinterpret_cast<void*>(&egl14_get_display_i)),
        make_method("eglGetDisplay", "(J)Landroid/opengl/EGLDisplay;",
                    reinterpret_cast<void*>(&egl14_get_display_j)),
        make_method("eglInitialize", "(Landroid/opengl/EGLDisplay;[II[II)Z",
                    reinterpret_cast<void*>(&egl14_initialize)),
        make_method("eglTerminate", "(Landroid/opengl/EGLDisplay;)Z",
                    reinterpret_cast<void*>(&egl14_terminate)),
        make_method("eglQueryString", "(Landroid/opengl/EGLDisplay;I)Ljava/lang/String;",
                    reinterpret_cast<void*>(&egl14_query_string)),
        make_method("eglGetConfigs",
                    "(Landroid/opengl/EGLDisplay;[Landroid/opengl/EGLConfig;II[II)Z",
                    reinterpret_cast<void*>(&egl14_get_configs)),
        make_method("eglChooseConfig",
                    "(Landroid/opengl/EGLDisplay;[II[Landroid/opengl/EGLConfig;II[II)Z",
                    reinterpret_cast<void*>(&egl14_choose_config)),
        make_method("eglGetConfigAttrib",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;I[II)Z",
                    reinterpret_cast<void*>(&egl14_get_config_attrib)),
        make_method("_eglCreateWindowSurface",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;Ljava/lang/Object;[II)"
                    "Landroid/opengl/EGLSurface;",
                    reinterpret_cast<void*>(&egl14_create_window_surface)),
        make_method("_eglCreateWindowSurfaceTexture",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;Ljava/lang/Object;[II)"
                    "Landroid/opengl/EGLSurface;",
                    reinterpret_cast<void*>(&egl14_create_window_surface)),
        make_method("eglCreatePbufferSurface",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;[II)"
                    "Landroid/opengl/EGLSurface;",
                    reinterpret_cast<void*>(&egl14_create_pbuffer_surface)),
        make_method("eglCreatePixmapSurface",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;I[II)"
                    "Landroid/opengl/EGLSurface;",
                    reinterpret_cast<void*>(&egl14_create_pixmap_unsupported)),
        make_method("eglDestroySurface",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;)Z",
                    reinterpret_cast<void*>(&egl14_destroy_surface)),
        make_method("eglQuerySurface",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I[II)Z",
                    reinterpret_cast<void*>(&egl14_query_surface)),
        make_method("eglBindAPI", "(I)Z", reinterpret_cast<void*>(&egl14_bind_api)),
        make_method("eglQueryAPI", "()I", reinterpret_cast<void*>(&egl14_query_api)),
        make_method("eglWaitClient", "()Z", reinterpret_cast<void*>(&egl14_wait_client)),
        make_method("eglReleaseThread", "()Z", reinterpret_cast<void*>(&egl14_release_thread)),
        make_method("eglCreatePbufferFromClientBuffer",
                    "(Landroid/opengl/EGLDisplay;IILandroid/opengl/EGLConfig;[II)"
                    "Landroid/opengl/EGLSurface;",
                    reinterpret_cast<void*>(&egl14_create_pbuffer_client_unsupported_i)),
        make_method("eglCreatePbufferFromClientBuffer",
                    "(Landroid/opengl/EGLDisplay;IJLandroid/opengl/EGLConfig;[II)"
                    "Landroid/opengl/EGLSurface;",
                    reinterpret_cast<void*>(&egl14_create_pbuffer_client_unsupported_j)),
        make_method("eglSurfaceAttrib",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;II)Z",
                    reinterpret_cast<void*>(&egl14_surface_attrib)),
        make_method("eglBindTexImage",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I)Z",
                    reinterpret_cast<void*>(&egl14_tex_image<true>)),
        make_method("eglReleaseTexImage",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I)Z",
                    reinterpret_cast<void*>(&egl14_tex_image<false>)),
        make_method("eglSwapInterval", "(Landroid/opengl/EGLDisplay;I)Z",
                    reinterpret_cast<void*>(&egl14_swap_interval)),
        make_method("eglCreateContext",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;"
                    "Landroid/opengl/EGLContext;[II)Landroid/opengl/EGLContext;",
                    reinterpret_cast<void*>(&egl14_create_context)),
        make_method("eglDestroyContext",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLContext;)Z",
                    reinterpret_cast<void*>(&egl14_destroy_context)),
        make_method("eglMakeCurrent",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;"
                    "Landroid/opengl/EGLSurface;Landroid/opengl/EGLContext;)Z",
                    reinterpret_cast<void*>(&egl14_make_current)),
        make_method("eglGetCurrentContext", "()Landroid/opengl/EGLContext;",
                    reinterpret_cast<void*>(&egl14_get_current_context)),
        make_method("eglGetCurrentSurface", "(I)Landroid/opengl/EGLSurface;",
                    reinterpret_cast<void*>(&egl14_get_current_surface)),
        make_method("eglGetCurrentDisplay", "()Landroid/opengl/EGLDisplay;",
                    reinterpret_cast<void*>(&egl14_get_current_display)),
        make_method("eglQueryContext",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLContext;I[II)Z",
                    reinterpret_cast<void*>(&egl14_query_context)),
        make_method("eglWaitGL", "()Z", reinterpret_cast<void*>(&egl14_wait_gl)),
        make_method("eglWaitNative", "(I)Z", reinterpret_cast<void*>(&egl14_wait_native)),
        make_method("eglSwapBuffers",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;)Z",
                    reinterpret_cast<void*>(&egl14_swap_buffers)),
        make_method("eglCopyBuffers",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I)Z",
                    reinterpret_cast<void*>(&egl14_copy_buffers)),
    };
    for (const auto& m : kMethods) {
        if (env->RegisterNatives(cls, &m, 1) != JNI_OK) env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
    return true;
}

bool register_eglext(JNIEnv* env) {
    jclass cls = env->FindClass("android/opengl/EGLExt");
    if (!cls) {
        env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_method("_nativeClassInit", "()V", reinterpret_cast<void*>(&egl14_native_class_init)),
        make_method("eglPresentationTimeANDROID",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;J)Z",
                    reinterpret_cast<void*>(&eglext_presentation_time)),
        make_method("eglGetNativeClientBufferANDROID", "(Landroid/hardware/HardwareBuffer;)J",
                    reinterpret_cast<void*>(&eglext_get_native_client_buffer)),
        make_method("eglDupNativeFenceFDANDROIDImpl",
                    "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSync;)I",
                    reinterpret_cast<void*>(&eglext_dup_native_fence_fd)),
    };
    for (const auto& m : kMethods) {
        if (env->RegisterNatives(cls, &m, 1) != JNI_OK) env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
    return true;
}

bool register_egl10_and_gl10(JNIEnv* env) {
    if (jclass cls = env->FindClass("com/google/android/gles_jni/EGLImpl")) {
        const JNINativeMethod kMethods[] = {
            make_method("_nativeClassInit", "()V", reinterpret_cast<void*>(&egl14_native_class_init)),
            make_method("eglInitialize", "(Ljavax/microedition/khronos/egl/EGLDisplay;[I)Z",
                        reinterpret_cast<void*>(&egl10_initialize)),
            make_method("eglQueryContext",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLContext;I[I)Z",
                        reinterpret_cast<void*>(&egl10_query_context)),
            make_method("eglQuerySurface",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLSurface;I[I)Z",
                        reinterpret_cast<void*>(&egl10_query_surface)),
            make_method("eglReleaseThread", "()Z", reinterpret_cast<void*>(&egl10_release_thread)),
            make_method("eglChooseConfig",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;[I"
                        "[Ljavax/microedition/khronos/egl/EGLConfig;I[I)Z",
                        reinterpret_cast<void*>(&egl10_choose_config)),
            make_method("eglGetConfigAttrib",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLConfig;I[I)Z",
                        reinterpret_cast<void*>(&egl10_get_config_attrib)),
            make_method("eglGetConfigs",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "[Ljavax/microedition/khronos/egl/EGLConfig;I[I)Z",
                        reinterpret_cast<void*>(&egl10_get_configs)),
            make_method("eglGetError", "()I", reinterpret_cast<void*>(&egl10_get_error)),
            make_method("eglDestroyContext",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLContext;)Z",
                        reinterpret_cast<void*>(&egl10_destroy_context)),
            make_method("eglDestroySurface",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLSurface;)Z",
                        reinterpret_cast<void*>(&egl10_destroy_surface)),
            make_method("eglMakeCurrent",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLSurface;"
                        "Ljavax/microedition/khronos/egl/EGLSurface;"
                        "Ljavax/microedition/khronos/egl/EGLContext;)Z",
                        reinterpret_cast<void*>(&egl10_make_current)),
            make_method("eglQueryString",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;I)Ljava/lang/String;",
                        reinterpret_cast<void*>(&egl10_query_string)),
            make_method("eglSwapBuffers",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLSurface;)Z",
                        reinterpret_cast<void*>(&egl10_swap_buffers)),
            make_method("eglTerminate", "(Ljavax/microedition/khronos/egl/EGLDisplay;)Z",
                        reinterpret_cast<void*>(&egl10_terminate)),
            make_method("eglCopyBuffers",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLSurface;Ljava/lang/Object;)Z",
                        reinterpret_cast<void*>(&egl10_copy_buffers)),
            make_method("eglWaitGL", "()Z", reinterpret_cast<void*>(&egl10_wait_gl)),
            make_method("eglWaitNative", "(ILjava/lang/Object;)Z",
                        reinterpret_cast<void*>(&egl10_wait_native)),
            make_method("getInitCount", "(Ljavax/microedition/khronos/egl/EGLDisplay;)I",
                        reinterpret_cast<void*>(&egl10_get_init_count)),
            make_method("_eglCreateContext",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLConfig;"
                        "Ljavax/microedition/khronos/egl/EGLContext;[I)J",
                        reinterpret_cast<void*>(&egl10_create_context)),
            make_method("_eglCreatePbufferSurface",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLConfig;[I)J",
                        reinterpret_cast<void*>(&egl10_create_pbuffer_surface)),
            make_method("_eglCreatePixmapSurface",
                        "(Ljavax/microedition/khronos/egl/EGLSurface;"
                        "Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLConfig;Ljava/lang/Object;[I)V",
                        reinterpret_cast<void*>(&egl10_create_pixmap_surface)),
            make_method("_eglCreateWindowSurface",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLConfig;Ljava/lang/Object;[I)J",
                        reinterpret_cast<void*>(&egl10_create_window_surface)),
            make_method("_eglCreateWindowSurfaceTexture",
                        "(Ljavax/microedition/khronos/egl/EGLDisplay;"
                        "Ljavax/microedition/khronos/egl/EGLConfig;Ljava/lang/Object;[I)J",
                        reinterpret_cast<void*>(&egl10_create_window_surface)),
            make_method("_eglGetDisplay", "(Ljava/lang/Object;)J",
                        reinterpret_cast<void*>(&egl10_get_display)),
            make_method("_eglGetCurrentContext", "()J",
                        reinterpret_cast<void*>(&egl10_get_current_context)),
            make_method("_eglGetCurrentDisplay", "()J",
                        reinterpret_cast<void*>(&egl10_get_current_display)),
            make_method("_eglGetCurrentSurface", "(I)J",
                        reinterpret_cast<void*>(&egl10_get_current_surface)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        env->DeleteLocalRef(cls);
    } else {
        env->ExceptionClear();
    }

    if (jclass cls = env->FindClass("com/google/android/gles_jni/GLImpl")) {
        const JNINativeMethod kMethods[] = {
            make_method("_nativeClassInit", "()V", reinterpret_cast<void*>(&glimpl_native_class_init)),
            make_method("glClearColor", "(FFFF)V", reinterpret_cast<void*>(&glimpl_glClearColor)),
            make_method("glClear", "(I)V", reinterpret_cast<void*>(&glimpl_glClear)),
            make_method("glViewport", "(IIII)V", reinterpret_cast<void*>(&glimpl_glViewport)),
            make_method("glGetError", "()I", reinterpret_cast<void*>(&glimpl_glGetError)),
            make_method("_glGetString", "(I)Ljava/lang/String;",
                        reinterpret_cast<void*>(&glimpl_glGetString)),
            make_method("glFlush", "()V", reinterpret_cast<void*>(&glimpl_glFlush)),
            make_method("glFinish", "()V", reinterpret_cast<void*>(&glimpl_glFinish)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        env->DeleteLocalRef(cls);
    } else {
        env->ExceptionClear();
    }

    if (jclass cls = env->FindClass("android/opengl/GLUtils")) {
        const JNINativeMethod kMethods[] = {
            make_method("native_getInternalFormat", "(Landroid/graphics/Bitmap;)I",
                        reinterpret_cast<void*>(&glutils_get_internal_format)),
            make_method("native_getType", "(Landroid/graphics/Bitmap;)I",
                        reinterpret_cast<void*>(&glutils_get_type)),
            make_method("native_texImage2D", "(IIILandroid/graphics/Bitmap;II)I",
                        reinterpret_cast<void*>(&glutils_tex_image_2d)),
            make_method("native_texSubImage2D", "(IIIILandroid/graphics/Bitmap;II)I",
                        reinterpret_cast<void*>(&glutils_tex_sub_image_2d)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        env->DeleteLocalRef(cls);
    } else {
        env->ExceptionClear();
    }

    return true;
}

}  // namespace

void* native_window_from_java(JNIEnv* env, jobject surface) {
    return extract_native_window_from_java(env, surface);
}

uint64_t surface_id_from_java_surface(JNIEnv* env, jobject surface) {
    if (!env || !surface || !g_egl_refs.surface_cls ||
        !env->IsInstanceOf(surface, g_egl_refs.surface_cls) ||
        !g_egl_refs.anw_from_surface) {
        return 0;
    }
    jobject surf_lock = nullptr;
    bool monitor_held = false;
    if (g_egl_refs.surface_lock_fid) {
        surf_lock = env->GetObjectField(surface, g_egl_refs.surface_lock_fid);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            surf_lock = nullptr;
        }
        if (surf_lock) {
            if (env->MonitorEnter(surf_lock) == JNI_OK) {
                monitor_held = true;
            } else if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        }
    }

    uint64_t sid = 0;
    void* win = g_egl_refs.anw_from_surface(env, surface);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        if (win && g_egl_refs.anw_release) g_egl_refs.anw_release(win);
        win = nullptr;
    }
    if (win) {
        jlong native_ptr = 0;
        if (g_egl_refs.surface_native_fid) {
            native_ptr = env->GetLongField(surface, g_egl_refs.surface_native_fid);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                native_ptr = 0;
            }
        }
        sid = HostSurfaceRegistry::instance().find_surface_id_by_window(win);
        if (sid != 0 && native_ptr != 0) {
            HostSurfaceRegistry::instance().record_native_surface_ptr(native_ptr, sid);
        }
        if (g_egl_refs.anw_release) g_egl_refs.anw_release(win);
    }

    if (monitor_held && surf_lock) {
        env->MonitorExit(surf_lock);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (surf_lock) {
        env->DeleteLocalRef(surf_lock);
    }
    return sid;
}

void set_opengl_native_window_ops(void* (*from_surface)(JNIEnv*, jobject),
                                  void (*release)(void*)) {
    g_egl_refs.anw_from_surface = from_surface;
    g_egl_refs.anw_release = release;
}

bool register_opengl_natives(JNIEnv* env, std::string* error) {
    // Only bind if framework.jar OpenGL classes exist on bootclasspath.
    jclass probe = env->FindClass("android/opengl/EGL14");
    if (!probe) {
        env->ExceptionClear();
        return true;
    }
    env->DeleteLocalRef(probe);

    // Register all OpenGL/EGL native methods FIRST before calling GetFieldID/GetMethodID,
    // because GetFieldID triggers class <clinit> (e.g., EGLContextImpl -> EGLContext -> EGLImpl._nativeClassInit).
    const bool ok = register_egl14(env) &&
                    register_eglext(env) &&
                    register_egl10_and_gl10(env) &&
                    register_gles20_and_gles30_natives(env, error);
    cache_egl_refs(env);
    return ok;
}

void shutdown_opengl_natives(JavaVM* vm) {
    HostEglLayer::instance().notify_shutdown();
    JNIEnv* env = nullptr;
    if (!vm || vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        g_egl_refs = {};
        return;
    }
    auto del = [&](jclass& c) {
        if (c) {
            env->DeleteGlobalRef(c);
            c = nullptr;
        }
    };
    del(g_egl_refs.egl14_handle_cls);
    del(g_egl_refs.egl14_dpy_cls);
    del(g_egl_refs.egl14_cfg_cls);
    del(g_egl_refs.egl14_ctx_cls);
    del(g_egl_refs.egl14_surf_cls);
    del(g_egl_refs.egl10_dpy_cls);
    del(g_egl_refs.egl10_cfg_cls);
    del(g_egl_refs.egl10_ctx_cls);
    del(g_egl_refs.egl10_surf_cls);
    del(g_egl_refs.surface_cls);
    del(g_egl_refs.surface_texture_cls);
    del(g_egl_refs.surface_holder_cls);
    del(g_egl_refs.surface_view_cls);
    auto del_obj = [&](jobject& o) {
        if (o) {
            env->DeleteGlobalRef(o);
            o = nullptr;
        }
    };
    del_obj(g_egl_refs.egl14_no_display);
    del_obj(g_egl_refs.egl14_no_context);
    del_obj(g_egl_refs.egl14_no_surface);
    g_egl_refs = {};
}

}  // namespace artlet::runtime::art
