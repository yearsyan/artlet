#include "runtime/surface_control_jni.hpp"

#include <atomic>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "graphics/host_surface_registry.hpp"
#include "graphics/host_surface_texture.hpp"
#include "runtime/hwui_bridge.hpp"
#include "runtime/capability_jni.hpp"

namespace artlet::runtime::art {
namespace {

using artlet::gfx::FrameSnapshot;
using artlet::gfx::HostSurfaceRegistry;
using artlet::gfx::HostSurfaceTextureRegistry;

std::atomic<const HwuiBridge*> g_hwui_bridge{nullptr};

JNINativeMethod make_method(const char* name, const char* sig, void* fn) {
    return JNINativeMethod{const_cast<char*>(name), const_cast<char*>(sig), fn};
}

std::string jstring_to_std(JNIEnv* env, jstring s) {
    if (!env || !s) return {};
    const char* utf = env->GetStringUTFChars(s, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(s, utf);
    return out;
}

// ---- SurfaceControl native methods ----

void sc_finalizer(void* ptr) {
    const uint64_t id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
    if (id != 0) {
        HostSurfaceRegistry::instance().release_surface_control(id);
    }
}

void tx_finalizer(void* ptr) {
    const uint64_t id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
    if (id != 0) {
        HostSurfaceRegistry::instance().destroy_transaction(id);
    }
}

void noop_finalizer(void* /*ptr*/) {}

jlong sc_native_create(JNIEnv* env,
                       jclass,
                       jobject /*session*/,
                       jstring name,
                       jint w,
                       jint h,
                       jint /*format*/,
                       jint flags,
                       jlong parent_obj,
                       jobject /*metadata*/) {
    const uint64_t id = HostSurfaceRegistry::instance().create_surface_control(
        jstring_to_std(env, name),
        parent_obj > 0 ? static_cast<uint64_t>(parent_obj) : 0u,
        static_cast<int32_t>(w),
        static_cast<int32_t>(h),
        static_cast<uint32_t>(flags));
    return static_cast<jlong>(id);
}

jlong sc_native_copy_from(JNIEnv*, jclass, jlong native_obj) {
    return static_cast<jlong>(HostSurfaceRegistry::instance().copy_surface_control(
        native_obj > 0 ? static_cast<uint64_t>(native_obj) : 0u));
}

jlong sc_native_get_sc_finalizer(JNIEnv*, jclass) {
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(&sc_finalizer));
}

jlong sc_native_get_tx_finalizer(JNIEnv*, jclass) {
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(&tx_finalizer));
}

jlong sc_native_get_noop_finalizer(JNIEnv*, jclass) {
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(&noop_finalizer));
}

void sc_native_disconnect(JNIEnv*, jclass, jlong native_obj) {
    if (native_obj > 0) {
        HostSurfaceRegistry::instance().disconnect_surface_control(
            static_cast<uint64_t>(native_obj));
    }
}

void sc_native_update_default_buffer_size(JNIEnv*, jclass, jlong native_obj, jint w, jint h) {
    if (native_obj > 0) {
        HostSurfaceRegistry::instance().update_default_buffer_size(
            static_cast<uint64_t>(native_obj), w, h);
    }
}

jlong sc_native_create_tx(JNIEnv*, jclass) {
    return static_cast<jlong>(HostSurfaceRegistry::instance().create_transaction());
}

void sc_native_apply_tx(JNIEnv*, jclass, jlong tx, jboolean /*sync*/, jboolean /*one_way*/) {
    if (tx > 0) HostSurfaceRegistry::instance().apply_transaction(static_cast<uint64_t>(tx));
}

void sc_native_merge_tx(JNIEnv*, jclass, jlong dst_tx, jlong src_tx) {
    if (dst_tx > 0 && src_tx > 0) {
        HostSurfaceRegistry::instance().merge_transaction(
            static_cast<uint64_t>(dst_tx), static_cast<uint64_t>(src_tx));
    }
}

void sc_native_clear_tx(JNIEnv*, jclass, jlong tx) {
    if (tx > 0) HostSurfaceRegistry::instance().clear_transaction(static_cast<uint64_t>(tx));
}

jlong sc_native_get_tx_id(JNIEnv*, jclass, jlong tx) {
    return tx > 0 ? tx : 0;
}

void sc_native_set_layer(JNIEnv*, jclass, jlong tx, jlong sc, jint z) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_layer(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), z);
    }
}

void sc_native_set_relative_layer(JNIEnv*, jclass, jlong tx, jlong sc, jlong rel, jint z) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_relative_layer(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc),
            rel > 0 ? static_cast<uint64_t>(rel) : 0u, z);
    }
}

void sc_native_set_position(JNIEnv*, jclass, jlong tx, jlong sc, jfloat x, jfloat y) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_position(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), x, y);
    }
}

void sc_native_set_scale(JNIEnv*, jclass, jlong tx, jlong sc, jfloat sx, jfloat sy) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_matrix(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), sx, 0.0f, 0.0f, sy);
    }
}

void sc_native_set_matrix(JNIEnv*, jclass, jlong tx, jlong sc,
                          jfloat dsdx, jfloat dtdx, jfloat dtdy, jfloat dsdy) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_matrix(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), dsdx, dtdx, dtdy, dsdy);
    }
}

void sc_native_set_window_crop(JNIEnv*, jclass, jlong tx, jlong sc,
                               jint l, jint t, jint r, jint b) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_crop(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), l, t, r, b);
    }
}

void sc_native_set_crop_f(JNIEnv*, jclass, jlong tx, jlong sc,
                          jfloat l, jfloat t, jfloat r, jfloat b) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_crop(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc),
            static_cast<int32_t>(l), static_cast<int32_t>(t),
            static_cast<int32_t>(r), static_cast<int32_t>(b));
    }
}

void sc_native_set_alpha(JNIEnv*, jclass, jlong tx, jlong sc, jfloat alpha) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_alpha(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), alpha);
    }
}

void sc_native_set_flags(JNIEnv*, jclass, jlong tx, jlong sc, jint flags, jint mask) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_flags(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc),
            static_cast<uint32_t>(flags), static_cast<uint32_t>(mask));
    }
}

void sc_native_reparent(JNIEnv*, jclass, jlong tx, jlong sc, jlong new_parent) {
    if (tx > 0 && sc > 0) {
        if (new_parent <= 0) {
            HostSurfaceRegistry::instance().tx_remove(
                static_cast<uint64_t>(tx), static_cast<uint64_t>(sc));
        } else {
            HostSurfaceRegistry::instance().tx_reparent(
                static_cast<uint64_t>(tx), static_cast<uint64_t>(sc),
                static_cast<uint64_t>(new_parent));
        }
    }
}

void sc_native_set_color(JNIEnv* env, jclass, jlong tx, jlong sc, jfloatArray color_arr) {
    if (tx <= 0 || sc <= 0 || !color_arr || env->GetArrayLength(color_arr) < 3) return;
    jfloat rgb[3] = {0, 0, 0};
    env->GetFloatArrayRegion(color_arr, 0, 3, rgb);
    HostSurfaceRegistry::instance().tx_set_color(
        static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), rgb[0], rgb[1], rgb[2]);
}

void sc_native_set_corner_radius(JNIEnv*, jclass, jlong tx, jlong sc, jfloat r) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_corner_radius(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), r);
    }
}

void sc_native_set_corner_radius4(JNIEnv*, jclass, jlong tx, jlong sc,
                                  jfloat tl, jfloat tr, jfloat bl, jfloat br) {
    if (tx > 0 && sc > 0) {
        const float max_r = std::max(std::max(tl, tr), std::max(bl, br));
        HostSurfaceRegistry::instance().tx_set_corner_radius(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), max_r);
    }
}

void sc_native_set_destination_frame(JNIEnv*, jclass, jlong tx, jlong sc,
                                     jint l, jint t, jint r, jint b) {
    if (tx > 0 && sc > 0) {
        HostSurfaceRegistry::instance().tx_set_destination_frame(
            static_cast<uint64_t>(tx), static_cast<uint64_t>(sc), r - l, b - t);
    }
}

// Benign no-ops for SurfaceFlinger-only metadata called by SurfaceView / ViewRootImpl.
void sc_noop_j(JNIEnv*, jclass, jlong) {}
// AOSP Java Transaction and ASurfaceTransaction_fromJava share the same edits.
// Keep callbacks alive when apply() returns before a buffer's acquire fence.
struct JavaTransactionListener {
    JavaVM* vm = nullptr;
    jobject listener = nullptr;

    JavaTransactionListener(JNIEnv* env, jobject object) {
        env->GetJavaVM(&vm);
        listener = env->NewGlobalRef(object);
    }

    template<class F>
    void with_env(F action) {
        if (!vm || !listener) return;
        JNIEnv* env = nullptr;
        bool attach = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED;
        if (attach) vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr);
        if (!env) return;
        action(env);
        if (attach) vm->DetachCurrentThread();
    }

    ~JavaTransactionListener() { with_env([&](JNIEnv* env) { env->DeleteGlobalRef(listener); }); }

    void dispatch(bool release) {
        with_env([&](JNIEnv* env) {
            if (env->PushLocalFrame(6) < 0) return;
            jclass cls = env->GetObjectClass(listener);
            if (release) {
                auto type = env->FindClass("android/hardware/SyncFence");
                auto empty = env->GetStaticMethodID(type, "createEmpty", "()Landroid/hardware/SyncFence;");
                auto fence = env->CallStaticObjectMethod(type, empty);
                auto accept = env->GetMethodID(cls, "accept", "(Ljava/lang/Object;)V");
                if (accept && fence) env->CallVoidMethod(listener, accept, fence);
            } else {
                auto call = env->GetMethodID(cls, "onTransactionCommitted", "()V");
                if (call) env->CallVoidMethod(listener, call);
            }
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }
            env->PopLocalFrame(nullptr);
        });
    }
};

void add_listener(JNIEnv* env, jlong tx, jobject listener, bool release) {
    if (!listener) return;
    auto target = std::make_shared<JavaTransactionListener>(env, listener);
    HostSurfaceRegistry::instance().tx_listener(tx, {nullptr,
        [target, release](void*, const gfx::TransactionStats*) { target->dispatch(release); }, release});
}

void sc_native_set_buffer(JNIEnv* env, jclass, jlong tx, jlong sc, jobject buffer,
                          jlong fence, jobject release) {
    gfx::ahb::Buffer* native = nullptr;
    if (buffer) {
        auto cls = env->GetObjectClass(buffer);
        auto field = env->GetFieldID(cls, "mNativeObject", "J");
        if (!field) return;
        native = reinterpret_cast<gfx::ahb::Buffer*>(env->GetLongField(buffer, field));
    }
    HostSurfaceRegistry::instance().tx_buffer(tx, sc, native, capabilities::duplicate_fence(fence));
    add_listener(env, tx, release, true);
}
void sc_noop_ji(JNIEnv*, jclass, jlong, jint) {}
void sc_noop_jji(JNIEnv*, jclass, jlong, jlong, jint) {}
void sc_noop_jjj(JNIEnv*, jclass, jlong, jlong, jlong) {}
void sc_noop_jjf(JNIEnv*, jclass, jlong, jlong, jfloat) {}
void sc_noop_jjff(JNIEnv*, jclass, jlong, jlong, jfloat, jfloat) {}
void sc_noop_jjz(JNIEnv*, jclass, jlong, jlong, jboolean) {}
void sc_noop_jj_obj(JNIEnv*, jclass, jlong, jlong, jobject) {}
void sc_noop_j_obj(JNIEnv*, jclass, jlong, jobject) {}
void sc_native_rate(JNIEnv*, jclass, jlong tx, jlong sc, jfloat rate, jint compat, jint strategy) {
    HostSurfaceRegistry::instance().tx_edit(tx, sc, [=](auto& s) {
        s.frame_rate = rate;
        s.compatibility = compat;
        s.change_strategy = strategy;
    });
}
void sc_noop_jj_iz(JNIEnv*, jclass, jlong, jlong, jint, jboolean) {}
void sc_noop_blur_regions(JNIEnv*, jclass, jlong, jlong, jlongArray, jint, jint, jint, jfloat, jfloat) {}
jint sc_ret_zero_j(JNIEnv*, jclass, jlong) { return 0; }
jint sc_ret_layer_id(JNIEnv*, jclass, jlong sc) { return static_cast<jint>(sc & 0x7FFFFFFF); }
jlong sc_ret_handle(JNIEnv*, jclass, jlong sc) { return sc; }
jstring sc_native_get_name(JNIEnv* env, jclass, jlong /*sc*/) {
    return env->NewStringUTF("ArtletSurfaceControl");
}

static jboolean draw_buffer(JNIEnv* env, jclass, jobject canvas, jlong surface_id,
                            jfloat width, jfloat height, jfloat alpha) {
    const auto* hwui = g_hwui_bridge.load(std::memory_order_acquire);
    auto draw = hwui ? hwui->raw_draw_hardware_buffer() : nullptr;
    if (!draw || !canvas) return JNI_FALSE;
    auto snap = HostSurfaceRegistry::instance().latest_frame(surface_id);
    if (!snap || !snap->hardware_buffer) return JNI_FALSE;
    jclass cls = env->GetObjectClass(canvas);
    if (!cls) return JNI_FALSE;
    auto field = env->GetFieldID(cls, "mNativeCanvasWrapper", "J");
    env->DeleteLocalRef(cls);
    if (!field) return JNI_FALSE;
    auto* wrapper = reinterpret_cast<void*>(env->GetLongField(canvas, field));
    if (!wrapper) return JNI_FALSE;
    auto draw_async = hwui->raw_draw_with_acquire();
    if (!draw_async && !HostSurfaceRegistry::instance().acquire_buffer(
            snap->hardware_buffer.get(), false)) return JNI_FALSE;
    auto* image = gfx::ahb::pending_image(snap->hardware_buffer.get());

    // The display list may survive both this frame and the Vulkan swapchain.
    struct Owner {
        uint64_t surface;
        std::shared_ptr<gfx::ahb::Buffer> buffer;
    };
    auto* owner = new Owner{static_cast<uint64_t>(surface_id), snap->hardware_buffer};
    auto pixels = [](void* p) -> const void* {
        return HostSurfaceRegistry::instance().read_buffer_pixels(static_cast<Owner*>(p)->buffer.get());
    };
    auto release = [](void* p) { delete static_cast<Owner*>(p); };
    auto sampled = [](void* p, int32_t result) {
        HostSurfaceRegistry::instance().record_buffer_draw(static_cast<Owner*>(p)->surface, result);
    };
    auto acquire = [](void* p) -> int32_t {
        return HostSurfaceRegistry::instance().acquire_buffer(static_cast<Owner*>(p)->buffer.get(), true);
    };
    const auto accepted = draw_async
            ? draw_async(wrapper, snap->width, snap->height, width, height, alpha, snap->opaque,
                         image, owner, pixels, release, sampled, acquire)
            : draw(wrapper, snap->width, snap->height, width, height, alpha, snap->opaque,
                   image, owner, pixels, release, sampled);
    if (accepted) return JNI_TRUE;
    delete owner;
    return JNI_FALSE;
}

static jlong begin_window_frame(JNIEnv*, jclass) {
    return static_cast<jlong>(HostSurfaceRegistry::instance().begin_frame());
}

static void window_frame_committed(JNIEnv*, jclass, jlong serial) {
    HostSurfaceRegistry::instance().frame_committed(serial);
}

bool register_surface_control(JNIEnv* env, std::string* error) {
    const JNINativeMethod frame_methods[] = {
        make_method("nativeDrawBuffer", "(Landroid/graphics/Canvas;JFFF)Z",
                    reinterpret_cast<void*>(&draw_buffer)),
        make_method("nativeBeginFrame", "()J", reinterpret_cast<void*>(&begin_window_frame)),
        make_method("nativeFrameCommitted", "(J)V", reinterpret_cast<void*>(&window_frame_committed)),
    };
    jclass layer = env->FindClass("dev/artlet/window/HostChildLayer");
    if (!layer || env->RegisterNatives(layer, frame_methods, std::size(frame_methods)) != JNI_OK) {
        if (error) *error = "Cannot install SurfaceControl frame callbacks";
        return false;
    }
    env->DeleteLocalRef(layer);
    jclass cls = env->FindClass("android/view/SurfaceControl");
    if (!cls) {
        env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_method("nativeCreate",
                    "(Landroid/view/SurfaceSession;Ljava/lang/String;IIIIJLandroid/os/Parcel;)J",
                    reinterpret_cast<void*>(&sc_native_create)),
        make_method("nativeCopyFromSurfaceControl", "(J)J",
                    reinterpret_cast<void*>(&sc_native_copy_from)),
        make_method("nativeGetNativeSurfaceControlFinalizer", "()J",
                    reinterpret_cast<void*>(&sc_native_get_sc_finalizer)),
        make_method("nativeDisconnect", "(J)V", reinterpret_cast<void*>(&sc_native_disconnect)),
        make_method("nativeUpdateDefaultBufferSize", "(JII)V",
                    reinterpret_cast<void*>(&sc_native_update_default_buffer_size)),
        make_method("nativeCreateTransaction", "()J", reinterpret_cast<void*>(&sc_native_create_tx)),
        make_method("nativeGetNativeTransactionFinalizer", "()J",
                    reinterpret_cast<void*>(&sc_native_get_tx_finalizer)),
        make_method("nativeApplyTransaction", "(JZZ)V", reinterpret_cast<void*>(&sc_native_apply_tx)),
        make_method("nativeSetBuffer", "(JJLandroid/hardware/HardwareBuffer;JLjava/util/function/Consumer;)V",
                    reinterpret_cast<void*>(&sc_native_set_buffer)),
        make_method("nativeUnsetBuffer", "(JJ)V",
                    reinterpret_cast<void*>(+[](JNIEnv*, jclass, jlong tx, jlong sc) {
                        HostSurfaceRegistry::instance().tx_unset_buffer(tx, sc);
                    })),
        make_method("nativeSetBufferTransform", "(JJI)V",
                    reinterpret_cast<void*>(+[](JNIEnv*, jclass, jlong tx, jlong sc, jint transform) {
                        HostSurfaceRegistry::instance().tx_edit(tx, sc, [=](auto& s) {
                            s.transform = transform;
                            s.dirty = true;
                        });
                    })),
        make_method("nativeSetDataSpace", "(JJI)V",
                    reinterpret_cast<void*>(+[](JNIEnv*, jclass, jlong tx, jlong sc, jint space) {
                        HostSurfaceRegistry::instance().tx_edit(tx, sc, [=](auto& s) { s.dataspace = space; });
                    })),
        make_method("nativeMergeTransaction", "(JJ)V", reinterpret_cast<void*>(&sc_native_merge_tx)),
        make_method("nativeClearTransaction", "(J)V", reinterpret_cast<void*>(&sc_native_clear_tx)),
        make_method("nativeSetAnimationTransaction", "(J)V", reinterpret_cast<void*>(&sc_noop_j)),
        make_method("nativeGetTransactionId", "(J)J", reinterpret_cast<void*>(&sc_native_get_tx_id)),
        make_method("nativeSetLayer", "(JJI)V", reinterpret_cast<void*>(&sc_native_set_layer)),
        make_method("nativeSetRelativeLayer", "(JJJI)V",
                    reinterpret_cast<void*>(&sc_native_set_relative_layer)),
        make_method("nativeSetPosition", "(JJFF)V", reinterpret_cast<void*>(&sc_native_set_position)),
        make_method("nativeSetScale", "(JJFF)V", reinterpret_cast<void*>(&sc_native_set_scale)),
        make_method("nativeSetMatrix", "(JJFFFF)V", reinterpret_cast<void*>(&sc_native_set_matrix)),
        make_method("nativeSetWindowCrop", "(JJIIII)V",
                    reinterpret_cast<void*>(&sc_native_set_window_crop)),
        make_method("nativeSetCrop", "(JJFFFF)V", reinterpret_cast<void*>(&sc_native_set_crop_f)),
        make_method("nativeSetAlpha", "(JJF)V", reinterpret_cast<void*>(&sc_native_set_alpha)),
        make_method("nativeSetFlags", "(JJII)V", reinterpret_cast<void*>(&sc_native_set_flags)),
        make_method("nativeReparent", "(JJJ)V", reinterpret_cast<void*>(&sc_native_reparent)),
        make_method("nativeSetColor", "(JJ[F)V", reinterpret_cast<void*>(&sc_native_set_color)),
        make_method("nativeSetCornerRadius", "(JJF)V",
                    reinterpret_cast<void*>(&sc_native_set_corner_radius)),
        make_method("nativeSetCornerRadius", "(JJFFFF)V",
                    reinterpret_cast<void*>(&sc_native_set_corner_radius4)),
        make_method("nativeSetDestinationFrame", "(JJIIII)V",
                    reinterpret_cast<void*>(&sc_native_set_destination_frame)),
        make_method("nativeSetTransparentRegionHint", "(JJLandroid/graphics/Region;)V",
                    reinterpret_cast<void*>(&sc_noop_jj_obj)),
        make_method("nativeSetBackgroundBlurRadius", "(JJI)V", reinterpret_cast<void*>(&sc_noop_jji)),
        make_method("nativeSetBlurRegions", "(JJ[JIIIFF)V",
                    reinterpret_cast<void*>(&sc_noop_blur_regions)),
        make_method("nativeSetDesiredHdrHeadroom", "(JJF)V", reinterpret_cast<void*>(&sc_noop_jjf)),
        make_method("nativeSetDesiredMaxHdrHeadroom", "(JJF)V", reinterpret_cast<void*>(&sc_noop_jjf)),
        make_method("nativeSetExtendedRangeBrightness", "(JJFF)V",
                    reinterpret_cast<void*>(&sc_noop_jjff)),
        make_method("nativeSetPictureProfileId", "(JJJ)V", reinterpret_cast<void*>(&sc_noop_jjj)),
        make_method("nativeSetColorSpaceAgnostic", "(JJZ)V", reinterpret_cast<void*>(&sc_noop_jjz)),
        make_method("nativeSetFrameRate", "(JJFII)V", reinterpret_cast<void*>(&sc_native_rate)),
        make_method("nativeSetFrameRateCategory", "(JJIZ)V", reinterpret_cast<void*>(&sc_noop_jj_iz)),
        make_method("nativeSetFrameRateSelectionPriority", "(JJI)V",
                    reinterpret_cast<void*>(&sc_noop_jji)),
        make_method("nativeSetFrameRateSelectionStrategy", "(JJI)V",
                    reinterpret_cast<void*>(&sc_noop_jji)),
        make_method("nativeSetDefaultFrameRateCompatibility", "(JJI)V",
                    reinterpret_cast<void*>(&sc_noop_jji)),
        make_method("nativeSetTransformHint", "(JI)V", reinterpret_cast<void*>(&sc_noop_ji)),
        make_method("nativeGetTransformHint", "(J)I", reinterpret_cast<void*>(&sc_ret_zero_j)),
        make_method("nativeSetFixedTransformHint", "(JJI)V", reinterpret_cast<void*>(&sc_noop_jji)),
        make_method("nativeGetLayerId", "(J)I", reinterpret_cast<void*>(&sc_ret_layer_id)),
        make_method("nativeGetHandle", "(J)J", reinterpret_cast<void*>(&sc_ret_handle)),
        make_method("nativeGetName", "(J)Ljava/lang/String;",
                    reinterpret_cast<void*>(&sc_native_get_name)),
        make_method("nativeSetDesiredPresentTimeNanos", "(JJ)V",
                    reinterpret_cast<void*>(+[](JNIEnv*, jclass, jlong tx, jlong time) {
                        HostSurfaceRegistry::instance().tx_timing(tx, time, false);
                    })),
        make_method("nativeSetFrameTimelineVsync", "(JJ)V",
                    reinterpret_cast<void*>(+[](JNIEnv*, jclass, jlong tx, jlong vsync) {
                        HostSurfaceRegistry::instance().tx_timing(tx, vsync, true);
                    })),
        make_method("nativeAddTransactionCommittedListener",
                    "(JLandroid/view/SurfaceControl$TransactionCommittedListener;)V",
                    reinterpret_cast<void*>(+[](JNIEnv* e, jclass, jlong tx, jobject listener) {
                        add_listener(e, tx, listener, false);
                    })),
        make_method("nativeAddTransactionCompletedListener", "(JLjava/util/function/Consumer;)V",
                    reinterpret_cast<void*>(&sc_noop_j_obj)),
        make_method("nativeGetJankDataListenerWrapperFinalizer", "()J",
                    reinterpret_cast<void*>(&sc_native_get_noop_finalizer)),
    };
    // Register one by one for optional future/API-37 methods so signature skew on an
    // unused helper never aborts registration of core SurfaceControl methods.
    for (const auto& m : kMethods) {
        if (env->RegisterNatives(cls, &m, 1) != JNI_OK) {
            env->ExceptionClear();
        }
    }
    env->DeleteLocalRef(cls);
    return true;
}

// ---- BLASTBufferQueue native methods ----

jlong bbq_native_create(JNIEnv* env, jclass, jstring name, jboolean update_dest) {
    return static_cast<jlong>(HostSurfaceRegistry::instance().create_bbq(
        jstring_to_std(env, name), update_dest == JNI_TRUE));
}

void bbq_native_destroy(JNIEnv*, jclass, jlong ptr) {
    if (ptr > 0) HostSurfaceRegistry::instance().destroy_bbq(static_cast<uint64_t>(ptr));
}

jobject bbq_native_get_surface(JNIEnv* env, jclass, jlong ptr, jboolean /*include_handle*/) {
    if (ptr <= 0) return nullptr;
    const uint64_t sid =
        HostSurfaceRegistry::instance().get_bbq_surface_id(static_cast<uint64_t>(ptr));
    if (sid == 0) return nullptr;
    auto surface = static_cast<jobject>(HostSurfaceRegistry::instance().create_java_surface(env, sid));
    if (surface) {
        if (jclass s_cls = env->GetObjectClass(surface)) {
            if (jfieldID fid = env->GetFieldID(s_cls, "mNativeObject", "J")) {
                const jlong native_ptr = env->GetLongField(surface, fid);
                if (native_ptr != 0) {
                    HostSurfaceRegistry::instance().record_native_surface_ptr(native_ptr, sid);
                }
            }
            if (env->ExceptionCheck()) env->ExceptionClear();
            env->DeleteLocalRef(s_cls);
        }
    }
    return surface;
}

jobject bbq_pixel_copy_surface(JNIEnv* env, jclass cls, jlong ptr) {
    return bbq_native_get_surface(env, cls, ptr, JNI_FALSE);
}

void bbq_native_update(JNIEnv*, jclass, jlong ptr, jlong sc, jlong w, jlong h, jint fmt) {
    if (ptr > 0) {
        HostSurfaceRegistry::instance().update_bbq(
            static_cast<uint64_t>(ptr),
            sc > 0 ? static_cast<uint64_t>(sc) : 0u,
            static_cast<int32_t>(w),
            static_cast<int32_t>(h),
            static_cast<int32_t>(fmt));
    }
}

void bbq_native_merge_with_next_tx(JNIEnv*, jclass, jlong /*ptr*/, jlong tx_ptr, jlong /*fnum*/) {
    if (tx_ptr > 0) {
        HostSurfaceRegistry::instance().apply_transaction(static_cast<uint64_t>(tx_ptr));
    }
}

void bbq_native_aidl_merge_tx(JNIEnv*, jclass, jlong /*ptr*/, jlong tx_ptr) {
    if (tx_ptr > 0) {
        HostSurfaceRegistry::instance().apply_transaction(static_cast<uint64_t>(tx_ptr));
    }
}

jlong bbq_native_get_last_acquired_frame_num(JNIEnv*, jclass, jlong ptr) {
    if (ptr <= 0) return 0;
    return static_cast<jlong>(
        HostSurfaceRegistry::instance().get_bbq_last_frame_num(static_cast<uint64_t>(ptr)));
}

void bbq_native_apply_pending_tx(JNIEnv*, jclass, jlong /*ptr*/, jlong /*fnum*/) {}

jboolean bbq_native_is_same_sc(JNIEnv*, jclass, jlong ptr, jlong sc) {
    if (ptr <= 0 || sc <= 0) return JNI_FALSE;
    return HostSurfaceRegistry::instance().is_same_surface_control(
               static_cast<uint64_t>(ptr), static_cast<uint64_t>(sc))
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean bbq_native_sync_next_tx(JNIEnv*, jclass, jlong, jobject, jboolean) { return JNI_FALSE; }
void bbq_native_noop_j(JNIEnv*, jclass, jlong) {}
void bbq_native_noop_j_obj(JNIEnv*, jclass, jlong, jobject) {}
jobject bbq_native_null_j(JNIEnv*, jclass, jlong) { return nullptr; }
jobject bbq_native_null_jj(JNIEnv*, jclass, jlong, jlong) { return nullptr; }

bool register_blast_buffer_queue(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/graphics/BLASTBufferQueue");
    if (!cls) {
        env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_method("nativeCreate", "(Ljava/lang/String;Z)J",
                    reinterpret_cast<void*>(&bbq_native_create)),
        make_method("nativeDestroy", "(J)V", reinterpret_cast<void*>(&bbq_native_destroy)),
        make_method("nativeGetSurface", "(JZ)Landroid/view/Surface;",
                    reinterpret_cast<void*>(&bbq_native_get_surface)),
        make_method("nativeAidlGetSurfaceForPixelCopy", "(J)Landroid/view/Surface;",
                    reinterpret_cast<void*>(&bbq_pixel_copy_surface)),
        make_method("nativeUpdate", "(JJJJI)V", reinterpret_cast<void*>(&bbq_native_update)),
        make_method("nativeAidlUpdate", "(JJJJI)V", reinterpret_cast<void*>(&bbq_native_update)),
        make_method("nativeMergeWithNextTransaction", "(JJJ)V",
                    reinterpret_cast<void*>(&bbq_native_merge_with_next_tx)),
        make_method("nativeAidlMergeWithNextTransaction", "(JJ)V",
                    reinterpret_cast<void*>(&bbq_native_aidl_merge_tx)),
        make_method("nativeGetLastAcquiredFrameNum", "(J)J",
                    reinterpret_cast<void*>(&bbq_native_get_last_acquired_frame_num)),
        make_method("nativeApplyPendingTransactions", "(JJ)V",
                    reinterpret_cast<void*>(&bbq_native_apply_pending_tx)),
        make_method("nativeIsSameSurfaceControl", "(JJ)Z",
                    reinterpret_cast<void*>(&bbq_native_is_same_sc)),
        make_method("nativeSyncNextTransaction", "(JLandroid/gui/ITransactionReadyCallback;Z)Z",
                    reinterpret_cast<void*>(&bbq_native_sync_next_tx)),
        make_method("nativeAidlSyncNextTransaction", "(JLandroid/gui/ITransactionReadyCallback;Z)Z",
                    reinterpret_cast<void*>(&bbq_native_sync_next_tx)),
        make_method("nativeStopContinuousSyncTransaction", "(J)V",
                    reinterpret_cast<void*>(&bbq_native_noop_j)),
        make_method("nativeAidlStopContinuousSyncTransaction", "(J)V",
                    reinterpret_cast<void*>(&bbq_native_noop_j)),
        make_method("nativeClearSyncTransaction", "(J)V",
                    reinterpret_cast<void*>(&bbq_native_noop_j)),
        make_method("nativeGatherPendingTransactions",
                    "(JJ)Landroid/view/SurfaceControl$Transaction;",
                    reinterpret_cast<void*>(&bbq_native_null_jj)),
        make_method("nativeSetTransactionHangCallback",
                    "(JLandroid/gui/ITransactionHangCallback;)V",
                    reinterpret_cast<void*>(&bbq_native_noop_j_obj)),
        make_method("nativeSetApplyToken", "(JLandroid/os/IBinder;)V",
                    reinterpret_cast<void*>(&bbq_native_noop_j_obj)),
        make_method("nativeSetWaitForBufferReleaseCallback",
                    "(JLandroid/graphics/BLASTBufferQueue$WaitForBufferReleaseCallback;)V",
                    reinterpret_cast<void*>(&bbq_native_noop_j_obj)),
        make_method("nativeSetCornerRadiiCallback",
                    "(JLandroid/graphics/BLASTBufferQueue$CornerRadiiCallback;)V",
                    reinterpret_cast<void*>(&bbq_native_noop_j_obj)),
        make_method("nativeGetIBinder", "(J)Landroid/os/IBinder;",
                    reinterpret_cast<void*>(&bbq_native_null_j)),
    };
    for (const auto& m : kMethods) {
        if (env->RegisterNatives(cls, &m, 1) != JNI_OK) {
            env->ExceptionClear();
        }
    }
    env->DeleteLocalRef(cls);
    return true;
}

// ---- SurfaceTexture JNI + postEventFromNative ----

struct SurfaceTextureJniBindings {
    JavaVM* vm = nullptr;
    jclass cls = nullptr;
    jfieldID mSurfaceTexture = nullptr;
    jfieldID mProducer = nullptr;
    jmethodID postEventFromNative = nullptr;
};

std::mutex g_st_jni_mu;
SurfaceTextureJniBindings g_st_jni;

struct SurfaceTextureCbCtx {
    jobject weak_self_global = nullptr;
};

void st_release_cb_ctx(void* raw_ctx) {
    auto* ctx = static_cast<SurfaceTextureCbCtx*>(raw_ctx);
    if (!ctx) return;
    if (ctx->weak_self_global) {
        JavaVM* vm = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_st_jni_mu);
            vm = g_st_jni.vm;
        }
        if (vm) {
            JNIEnv* env = nullptr;
            bool attached = false;
            if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
                if (vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) == JNI_OK) attached = true;
            }
            if (env) {
                env->DeleteGlobalRef(ctx->weak_self_global);
            }
            if (attached) vm->DetachCurrentThread();
        }
        ctx->weak_self_global = nullptr;
    }
    delete ctx;
}

void st_on_frame_available(uint64_t /*st_id*/, void* raw_ctx) {
    auto* ctx = static_cast<SurfaceTextureCbCtx*>(raw_ctx);
    if (!ctx || !ctx->weak_self_global) return;

    JavaVM* vm = nullptr;
    jclass cls = nullptr;
    jmethodID post_mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_st_jni_mu);
        vm = g_st_jni.vm;
        cls = g_st_jni.cls;
        post_mid = g_st_jni.postEventFromNative;
    }
    if (!vm || !cls || !post_mid) return;

    JNIEnv* env = nullptr;
    bool attached = false;
    jint rc = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (rc == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) == JNI_OK) {
            attached = true;
        } else {
            return;
        }
    } else if (rc != JNI_OK) {
        return;
    }
    if (env) {
        env->CallStaticVoidMethod(cls, post_mid, ctx->weak_self_global);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
}

uint64_t get_st_id(JNIEnv* env, jobject st_obj) {
    if (!env || !st_obj || !g_st_jni.mSurfaceTexture) return 0;
    const jlong raw = env->GetLongField(st_obj, g_st_jni.mSurfaceTexture);
    return raw > 0 ? static_cast<uint64_t>(raw) : 0u;
}

void st_native_init(JNIEnv* env,
                    jobject thiz,
                    jboolean is_detached,
                    jint tex_name,
                    jboolean /*single_buffer_mode*/,
                    jobject weak_self) {
    auto* ctx = new SurfaceTextureCbCtx();
    if (weak_self) {
        ctx->weak_self_global = env->NewGlobalRef(weak_self);
    }
    const uint64_t st_id = HostSurfaceTextureRegistry::instance().create(
        is_detached == JNI_TRUE, static_cast<uint32_t>(tex_name),
        &st_on_frame_available, ctx, &st_release_cb_ctx);
    const uint64_t prod_sid = HostSurfaceTextureRegistry::instance().producer_surface_id(st_id);
    if (g_st_jni.mSurfaceTexture) {
        env->SetLongField(thiz, g_st_jni.mSurfaceTexture, static_cast<jlong>(st_id));
    }
    if (g_st_jni.mProducer) {
        env->SetLongField(thiz, g_st_jni.mProducer, static_cast<jlong>(prod_sid));
    }
}

void st_native_finalize(JNIEnv* env, jobject thiz) {
    const uint64_t st_id = get_st_id(env, thiz);
    if (st_id != 0) {
        HostSurfaceTextureRegistry::instance().destroy(st_id);
        env->SetLongField(thiz, g_st_jni.mSurfaceTexture, 0);
        if (g_st_jni.mProducer) env->SetLongField(thiz, g_st_jni.mProducer, 0);
    }
}

void st_native_get_transform_matrix(JNIEnv* env, jobject thiz, jfloatArray mtx) {
    if (!mtx || env->GetArrayLength(mtx) < 16) return;
    float tmp[16]{};
    HostSurfaceTextureRegistry::instance().get_transform_matrix(get_st_id(env, thiz), tmp);
    env->SetFloatArrayRegion(mtx, 0, 16, tmp);
}

jlong st_native_get_timestamp(JNIEnv* env, jobject thiz) {
    return static_cast<jlong>(
        HostSurfaceTextureRegistry::instance().get_timestamp(get_st_id(env, thiz)));
}

jint st_native_get_dataspace(JNIEnv* env, jobject thiz) {
    return static_cast<jint>(
        HostSurfaceTextureRegistry::instance().get_dataspace(get_st_id(env, thiz)));
}

void st_native_set_default_buffer_size(JNIEnv* env, jobject thiz, jint w, jint h) {
    const uint64_t st_id = get_st_id(env, thiz);
    if (st_id != 0) {
        HostSurfaceTextureRegistry::instance().set_default_buffer_size(st_id, w, h);
    }
}

void st_native_update_tex_image(JNIEnv* env, jobject thiz) {
    const uint64_t st_id = get_st_id(env, thiz);
    if (st_id == 0) return;
    const int32_t rc = HostSurfaceTextureRegistry::instance().update_tex_image(st_id);
    if (rc != 0) {
        jclass ex = env->FindClass("java/lang/RuntimeException");
        if (ex) env->ThrowNew(ex, "SurfaceTexture.updateTexImage failed (no current GL context or detached)");
    }
}

void st_native_release_tex_image(JNIEnv* env, jobject thiz) {
    const uint64_t st_id = get_st_id(env, thiz);
    if (st_id != 0) HostSurfaceTextureRegistry::instance().release_tex_image(st_id);
}

jint st_native_detach_from_gl(JNIEnv* env, jobject thiz) {
    return static_cast<jint>(
        HostSurfaceTextureRegistry::instance().detach_from_gl_context(get_st_id(env, thiz)));
}

jint st_native_attach_to_gl(JNIEnv* env, jobject thiz, jint tex_name) {
    return static_cast<jint>(HostSurfaceTextureRegistry::instance().attach_to_gl_context(
        get_st_id(env, thiz), static_cast<uint32_t>(tex_name)));
}

void st_native_release(JNIEnv* env, jobject thiz) {
    const uint64_t st_id = get_st_id(env, thiz);
    if (st_id != 0) HostSurfaceTextureRegistry::instance().release(st_id);
}

jboolean st_native_is_released(JNIEnv* env, jobject thiz) {
    return HostSurfaceTextureRegistry::instance().is_released(get_st_id(env, thiz)) ? JNI_TRUE
                                                                                     : JNI_FALSE;
}

bool register_surface_texture(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/graphics/SurfaceTexture");
    if (!cls) {
        env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_method("nativeInit", "(ZIZLjava/lang/ref/WeakReference;)V",
                    reinterpret_cast<void*>(&st_native_init)),
        make_method("nativeFinalize", "()V", reinterpret_cast<void*>(&st_native_finalize)),
        make_method("nativeGetTransformMatrix", "([F)V",
                    reinterpret_cast<void*>(&st_native_get_transform_matrix)),
        make_method("nativeGetTimestamp", "()J", reinterpret_cast<void*>(&st_native_get_timestamp)),
        make_method("nativeGetDataSpace", "()I", reinterpret_cast<void*>(&st_native_get_dataspace)),
        make_method("nativeSetDefaultBufferSize", "(II)V",
                    reinterpret_cast<void*>(&st_native_set_default_buffer_size)),
        make_method("nativeUpdateTexImage", "()V",
                    reinterpret_cast<void*>(&st_native_update_tex_image)),
        make_method("nativeReleaseTexImage", "()V",
                    reinterpret_cast<void*>(&st_native_release_tex_image)),
        make_method("nativeDetachFromGLContext", "()I",
                    reinterpret_cast<void*>(&st_native_detach_from_gl)),
        make_method("nativeAttachToGLContext", "(I)I",
                    reinterpret_cast<void*>(&st_native_attach_to_gl)),
        make_method("nativeRelease", "()V", reinterpret_cast<void*>(&st_native_release)),
        make_method("nativeIsReleased", "()Z", reinterpret_cast<void*>(&st_native_is_released)),
    };
    for (const auto& m : kMethods) {
        if (env->RegisterNatives(cls, &m, 1) != JNI_OK) {
            env->ExceptionClear();
        }
    }

    JavaVM* vm = nullptr;
    env->GetJavaVM(&vm);
    {
        std::lock_guard<std::mutex> lock(g_st_jni_mu);
        g_st_jni.vm = vm;
        g_st_jni.cls = static_cast<jclass>(env->NewGlobalRef(cls));
        g_st_jni.mSurfaceTexture = env->GetFieldID(cls, "mSurfaceTexture", "J");
        if (env->ExceptionCheck()) env->ExceptionClear();
        g_st_jni.mProducer = env->GetFieldID(cls, "mProducer", "J");
        if (env->ExceptionCheck()) env->ExceptionClear();
        g_st_jni.postEventFromNative = env->GetStaticMethodID(
            cls, "postEventFromNative", "(Ljava/lang/ref/WeakReference;)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
    return true;
}

// ---- Surface additional host natives (BLAST + SurfaceTexture + SurfaceControl) ----

jlong surface_native_get_from_bbq(JNIEnv*, jclass, jlong native_obj, jlong bbq_ptr) {
    if (bbq_ptr <= 0) return 0;
    const uint64_t sid =
        HostSurfaceRegistry::instance().get_bbq_surface_id(static_cast<uint64_t>(bbq_ptr));
    if (sid == 0) return 0;
    return static_cast<jlong>(HostSurfaceRegistry::instance().get_native_surface_ptr(
        sid, static_cast<int64_t>(native_obj)));
}

jlong surface_native_create_from_st(JNIEnv* env, jclass, jobject st_obj) {
    const uint64_t st_id = get_st_id(env, st_obj);
    if (st_id == 0) {
        jclass ex = env->FindClass("java/lang/IllegalArgumentException");
        if (ex) env->ThrowNew(ex, "SurfaceTexture has already been released");
        return 0;
    }
    const uint64_t sid = HostSurfaceTextureRegistry::instance().producer_surface_id(st_id);
    if (sid == 0) {
        jclass ex = env->FindClass("java/lang/IllegalArgumentException");
        if (ex) env->ThrowNew(ex, "SurfaceTexture producer surface is invalid");
        return 0;
    }
    return static_cast<jlong>(HostSurfaceRegistry::instance().get_native_surface_ptr(sid, 0));
}

constexpr uint32_t kSurfaceParcelMagic = 0x41535231u;  // "ASR1"
constexpr uint32_t kSurfaceParcelVersion = 1u;

jmethodID g_surf_ext_release_mid = nullptr;
jclass g_surf_ext_cls = nullptr;

void surface_native_write_to_parcel(JNIEnv* env, jclass, jlong native_obj, jobject dest) {
    if (!env || !dest) {
        if (env) {
            jclass ex = env->FindClass("java/lang/IllegalArgumentException");
            if (ex) {
                env->ThrowNew(ex, "dest parcel must not be null");
                env->DeleteLocalRef(ex);
            }
        }
        return;
    }
    uint64_t sid = 0;
    uint64_t gen = 0;
    if (native_obj != 0) {
        HostSurfaceRegistry::instance().find_surface_by_native_ptr(native_obj, &sid, &gen);
    }
    jclass p_cls = env->GetObjectClass(dest);
    if (!p_cls) return;
    jmethodID write_int = env->GetMethodID(p_cls, "writeInt", "(I)V");
    jmethodID write_long = env->GetMethodID(p_cls, "writeLong", "(J)V");
    env->DeleteLocalRef(p_cls);
    if (!write_int || !write_long) return;
    env->CallVoidMethod(dest, write_int, static_cast<jint>(kSurfaceParcelMagic));
    env->CallVoidMethod(dest, write_int, static_cast<jint>(kSurfaceParcelVersion));
    env->CallVoidMethod(dest, write_long, static_cast<jlong>(sid));
    env->CallVoidMethod(dest, write_long, static_cast<jlong>(gen));
}

jlong surface_native_read_from_parcel(JNIEnv* env, jclass, jlong existing_native_obj, jobject src) {
    if (!env || !src) {
        if (env) {
            jclass ex = env->FindClass("java/lang/IllegalArgumentException");
            if (ex) {
                env->ThrowNew(ex, "source parcel must not be null");
                env->DeleteLocalRef(ex);
            }
        }
        return existing_native_obj;
    }
    jclass p_cls = env->GetObjectClass(src);
    if (!p_cls) return existing_native_obj;
    jmethodID read_int = env->GetMethodID(p_cls, "readInt", "()I");
    jmethodID read_long = env->GetMethodID(p_cls, "readLong", "()J");
    env->DeleteLocalRef(p_cls);
    if (!read_int || !read_long) return existing_native_obj;

    const uint32_t magic = static_cast<uint32_t>(env->CallIntMethod(src, read_int));
    const uint32_t version = static_cast<uint32_t>(env->CallIntMethod(src, read_int));
    if (env->ExceptionCheck()) return existing_native_obj;
    if (magic != kSurfaceParcelMagic || version != kSurfaceParcelVersion) {
        jclass ex = env->FindClass("android/os/BadParcelableException");
        if (ex) {
            env->ThrowNew(ex, "Invalid Artlet Surface parcel token");
            env->DeleteLocalRef(ex);
        }
        return existing_native_obj;
    }
    const uint64_t sid = static_cast<uint64_t>(env->CallLongMethod(src, read_long));
    const uint64_t gen = static_cast<uint64_t>(env->CallLongMethod(src, read_long));
    if (env->ExceptionCheck()) return existing_native_obj;

    jlong next_ptr = 0;
    if (sid != 0) {
        artlet::gfx::CameraSurfaceDesc desc{};
        if (HostSurfaceRegistry::instance().describe_camera_surface(sid, &desc) &&
            desc.alive && desc.generation == gen) {
            next_ptr = static_cast<jlong>(
                HostSurfaceRegistry::instance().get_native_surface_ptr(sid, existing_native_obj));
        }
    }

    if (existing_native_obj != 0 && existing_native_obj != next_ptr &&
        g_surf_ext_cls && g_surf_ext_release_mid) {
        env->CallStaticVoidMethod(g_surf_ext_cls, g_surf_ext_release_mid, existing_native_obj);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    return next_ptr;
}

bool register_surface_extensions(JNIEnv* env, std::string* /*error*/) {
    jclass cls = env->FindClass("android/view/Surface");
    if (!cls) {
        env->ExceptionClear();
        return true;
    }
    g_surf_ext_cls = static_cast<jclass>(env->NewGlobalRef(cls));
    g_surf_ext_release_mid = env->GetStaticMethodID(cls, "nativeRelease", "(J)V");
    if (env->ExceptionCheck()) env->ExceptionClear();

    const JNINativeMethod kMethods[] = {
        make_method("nativeGetFromBlastBufferQueue", "(JJ)J",
                    reinterpret_cast<void*>(&surface_native_get_from_bbq)),
        make_method("nativeCreateFromSurfaceTexture", "(Landroid/graphics/SurfaceTexture;)J",
                    reinterpret_cast<void*>(&surface_native_create_from_st)),
        make_method("nativeWriteToParcel", "(JLandroid/os/Parcel;)V",
                    reinterpret_cast<void*>(&surface_native_write_to_parcel)),
        make_method("nativeReadFromParcel", "(JLandroid/os/Parcel;)J",
                    reinterpret_cast<void*>(&surface_native_read_from_parcel)),
    };
    for (const auto& m : kMethods) {
        if (env->RegisterNatives(cls, &m, 1) != JNI_OK) {
            env->ExceptionClear();
        }
    }
    env->DeleteLocalRef(cls);
    return true;
}

// ---- TextureLayer + HardwareRenderer + TextureView JNI ----

int32_t hwui_texture_snapshot_callback(uint64_t surface_texture_id,
                                       HwuiTextureLayerFrame* out_frame,
                                       void* /*userdata*/) {
    if (!out_frame || surface_texture_id == 0) return 0;
    auto snap = HostSurfaceTextureRegistry::instance().snapshot_frame(surface_texture_id);
    if (!snap || snap->rgba.empty() || snap->width <= 0 || snap->height <= 0) {
        return 0;
    }
    auto* heap_holder = new std::shared_ptr<const FrameSnapshot>(std::move(snap));
    const auto& s = **heap_holder;
    out_frame->rgba_pixels = s.rgba.data();
    out_frame->width = s.width;
    out_frame->height = s.height;
    out_frame->stride_bytes = s.width * 4;
    out_frame->has_transform = 0;
    out_frame->release_fn = [](void* ctx) {
        delete static_cast<std::shared_ptr<const FrameSnapshot>*>(ctx);
    };
    out_frame->release_ctx = heap_holder;
    return 1;
}

jboolean tl_n_prepare(JNIEnv*, jclass, jlong layer_ptr, jint w, jint h, jboolean is_opaque) {
    auto* hwui = g_hwui_bridge.load(std::memory_order_acquire);
    if (!hwui) return JNI_FALSE;
    return hwui->texture_layer_prepare(layer_ptr, w, h, is_opaque == JNI_TRUE) ? JNI_TRUE
                                                                               : JNI_FALSE;
}

void tl_n_set_paint(JNIEnv*, jclass, jlong layer_ptr, jlong paint_ptr) {
    if (auto* hwui = g_hwui_bridge.load(std::memory_order_acquire)) {
        hwui->texture_layer_set_paint(layer_ptr, paint_ptr);
    }
}

void tl_n_set_transform(JNIEnv*, jclass, jlong layer_ptr, jlong matrix_ptr) {
    if (auto* hwui = g_hwui_bridge.load(std::memory_order_acquire)) {
        hwui->texture_layer_set_transform(layer_ptr, matrix_ptr);
    }
}

void tl_n_set_surface_texture(JNIEnv* env, jclass, jlong layer_ptr, jobject st_obj) {
    if (auto* hwui = g_hwui_bridge.load(std::memory_order_acquire)) {
        hwui->texture_layer_set_surface_texture_id(layer_ptr, get_st_id(env, st_obj));
    }
}

void tl_n_update_surface_texture(JNIEnv*, jclass, jlong layer_ptr) {
    if (auto* hwui = g_hwui_bridge.load(std::memory_order_acquire)) {
        hwui->texture_layer_mark_updated(layer_ptr);
    }
}

jlong hr_n_create_texture_layer(JNIEnv*, jclass, jlong /*proxy_ptr*/) {
    auto* hwui = g_hwui_bridge.load(std::memory_order_acquire);
    return hwui ? static_cast<jlong>(hwui->create_texture_layer()) : 0;
}

void hr_n_push_layer_update(JNIEnv*, jclass, jlong /*proxy_ptr*/, jlong /*layer_ptr*/) {}
void hr_n_cancel_layer_update(JNIEnv*, jclass, jlong /*proxy_ptr*/, jlong /*layer_ptr*/) {}

void hr_n_detach_surface_texture(JNIEnv*, jclass, jlong /*proxy_ptr*/, jlong layer_ptr) {
    if (auto* hwui = g_hwui_bridge.load(std::memory_order_acquire)) {
        hwui->texture_layer_detach(layer_ptr);
    }
}

jboolean hr_n_copy_layer_into(JNIEnv*, jclass, jlong /*proxy_ptr*/, jlong layer_ptr,
                              jlong bitmap_handle) {
    auto* hwui = g_hwui_bridge.load(std::memory_order_acquire);
    if (!hwui) return JNI_FALSE;
    return hwui->texture_layer_copy_into_bitmap(layer_ptr, bitmap_handle) ? JNI_TRUE : JNI_FALSE;
}

void hr_n_merge_with_next_tx(JNIEnv*, jclass, jlong /*proxy_ptr*/, jlong tx_ptr, jlong /*fnum*/) {
    if (tx_ptr > 0) {
        HostSurfaceRegistry::instance().apply_transaction(static_cast<uint64_t>(tx_ptr));
    }
}

void hr_n_apply_pending_tx(JNIEnv*, jclass, jlong /*proxy_ptr*/, jlong /*fnum*/) {}

jfieldID g_tv_native_window_fid = nullptr;
jclass g_surface_cls_global = nullptr;
jmethodID g_surface_lock_canvas_mid = nullptr;
jmethodID g_surface_unlock_canvas_mid = nullptr;
jmethodID g_surface_release_mid = nullptr;

std::mutex g_tv_lock_mu;
std::unordered_map<jlong, jlong> g_tv_locked_surface_ptrs;

void release_stale_tv_lock(JNIEnv* env, jlong native_win) {
    if (native_win == 0) return;
    jlong stale_locked_ptr = 0;
    {
        std::lock_guard<std::mutex> lock(g_tv_lock_mu);
        auto it = g_tv_locked_surface_ptrs.find(native_win);
        if (it != g_tv_locked_surface_ptrs.end()) {
            stale_locked_ptr = it->second;
            g_tv_locked_surface_ptrs.erase(it);
        }
    }
    if (stale_locked_ptr != 0 && env && g_surface_cls_global && g_surface_release_mid) {
        env->CallStaticVoidMethod(g_surface_cls_global, g_surface_release_mid, stale_locked_ptr);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
}

void tv_n_create_native_window(JNIEnv* env, jobject thiz, jobject st_obj) {
    if (!g_tv_native_window_fid) return;
    const jlong existing = env->GetLongField(thiz, g_tv_native_window_fid);
    const uint64_t st_id = get_st_id(env, st_obj);
    const uint64_t sid = st_id != 0 ? HostSurfaceTextureRegistry::instance().producer_surface_id(st_id) : 0;
    const jlong next_ptr =
        sid != 0 ? static_cast<jlong>(HostSurfaceRegistry::instance().get_native_surface_ptr(sid, existing))
                 : 0;
    if (existing != 0 && existing != next_ptr) {
        release_stale_tv_lock(env, existing);
        if (g_surface_cls_global && g_surface_release_mid) {
            env->CallStaticVoidMethod(g_surface_cls_global, g_surface_release_mid, existing);
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
    }
    env->SetLongField(thiz, g_tv_native_window_fid, next_ptr);
}

void tv_n_destroy_native_window(JNIEnv* env, jobject thiz) {
    if (!g_tv_native_window_fid) return;
    const jlong existing = env->GetLongField(thiz, g_tv_native_window_fid);
    env->SetLongField(thiz, g_tv_native_window_fid, 0);
    if (existing != 0) {
        release_stale_tv_lock(env, existing);
        if (g_surface_cls_global && g_surface_release_mid) {
            env->CallStaticVoidMethod(g_surface_cls_global, g_surface_release_mid, existing);
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
    }
}

jboolean tv_n_lock_canvas(JNIEnv* env, jclass, jlong native_win, jobject canvas, jobject dirty) {
    if (native_win == 0 || !canvas || !g_surface_cls_global || !g_surface_lock_canvas_mid) {
        return JNI_FALSE;
    }
    const jlong locked_ptr = env->CallStaticLongMethod(
        g_surface_cls_global, g_surface_lock_canvas_mid, native_win, canvas, dirty);
    if (env->ExceptionCheck() || locked_ptr == 0) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return JNI_FALSE;
    }
    jlong prev_locked_ptr = 0;
    {
        std::lock_guard<std::mutex> lock(g_tv_lock_mu);
        auto it = g_tv_locked_surface_ptrs.find(native_win);
        if (it != g_tv_locked_surface_ptrs.end() && it->second != locked_ptr) {
            prev_locked_ptr = it->second;
        }
        g_tv_locked_surface_ptrs[native_win] = locked_ptr;
    }
    if (prev_locked_ptr != 0 && g_surface_release_mid) {
        env->CallStaticVoidMethod(g_surface_cls_global, g_surface_release_mid, prev_locked_ptr);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    return JNI_TRUE;
}

void tv_n_unlock_canvas_and_post(JNIEnv* env, jclass, jlong native_win, jobject canvas) {
    if (native_win == 0 || !canvas || !g_surface_cls_global || !g_surface_unlock_canvas_mid) {
        return;
    }
    jlong locked_ptr = 0;
    {
        std::lock_guard<std::mutex> lock(g_tv_lock_mu);
        auto it = g_tv_locked_surface_ptrs.find(native_win);
        if (it != g_tv_locked_surface_ptrs.end()) {
            locked_ptr = it->second;
            g_tv_locked_surface_ptrs.erase(it);
        }
    }
    const jlong target = locked_ptr != 0 ? locked_ptr : native_win;
    env->CallStaticVoidMethod(g_surface_cls_global, g_surface_unlock_canvas_mid, target, canvas);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (locked_ptr != 0 && g_surface_release_mid) {
        env->CallStaticVoidMethod(g_surface_cls_global, g_surface_release_mid, locked_ptr);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
}

bool register_texture_layer_and_view(JNIEnv* env, std::string* /*error*/) {
    if (jclass surf_cls = env->FindClass("android/view/Surface")) {
        g_surface_cls_global = static_cast<jclass>(env->NewGlobalRef(surf_cls));
        g_surface_lock_canvas_mid = env->GetStaticMethodID(
            surf_cls, "nativeLockCanvas", "(JLandroid/graphics/Canvas;Landroid/graphics/Rect;)J");
        g_surface_unlock_canvas_mid = env->GetStaticMethodID(
            surf_cls, "nativeUnlockCanvasAndPost", "(JLandroid/graphics/Canvas;)V");
        g_surface_release_mid = env->GetStaticMethodID(surf_cls, "nativeRelease", "(J)V");
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(surf_cls);
    } else {
        env->ExceptionClear();
    }

    if (jclass tl_cls = env->FindClass("android/graphics/TextureLayer")) {
        const JNINativeMethod kMethods[] = {
            make_method("nPrepare", "(JIIZ)Z", reinterpret_cast<void*>(&tl_n_prepare)),
            make_method("nSetLayerPaint", "(JJ)V", reinterpret_cast<void*>(&tl_n_set_paint)),
            make_method("nSetTransform", "(JJ)V", reinterpret_cast<void*>(&tl_n_set_transform)),
            make_method("nSetSurfaceTexture", "(JLandroid/graphics/SurfaceTexture;)V",
                        reinterpret_cast<void*>(&tl_n_set_surface_texture)),
            make_method("nUpdateSurfaceTexture", "(J)V",
                        reinterpret_cast<void*>(&tl_n_update_surface_texture)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(tl_cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        env->DeleteLocalRef(tl_cls);
    } else {
        env->ExceptionClear();
    }

    if (jclass hr_cls = env->FindClass("android/graphics/HardwareRenderer")) {
        const JNINativeMethod kMethods[] = {
            make_method("nCreateTextureLayer", "(J)J",
                        reinterpret_cast<void*>(&hr_n_create_texture_layer)),
            make_method("nPushLayerUpdate", "(JJ)V",
                        reinterpret_cast<void*>(&hr_n_push_layer_update)),
            make_method("nCancelLayerUpdate", "(JJ)V",
                        reinterpret_cast<void*>(&hr_n_cancel_layer_update)),
            make_method("nDetachSurfaceTexture", "(JJ)V",
                        reinterpret_cast<void*>(&hr_n_detach_surface_texture)),
            make_method("nCopyLayerInto", "(JJJ)Z",
                        reinterpret_cast<void*>(&hr_n_copy_layer_into)),
            make_method("nMergeWithNextTransaction", "(JJJ)V",
                        reinterpret_cast<void*>(&hr_n_merge_with_next_tx)),
            make_method("nApplyPendingTransactions", "(JJ)V",
                        reinterpret_cast<void*>(&hr_n_apply_pending_tx)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(hr_cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        env->DeleteLocalRef(hr_cls);
    } else {
        env->ExceptionClear();
    }

    if (jclass tv_cls = env->FindClass("android/view/TextureView")) {
        const JNINativeMethod kMethods[] = {
            make_method("nCreateNativeWindow", "(Landroid/graphics/SurfaceTexture;)V",
                        reinterpret_cast<void*>(&tv_n_create_native_window)),
            make_method("nDestroyNativeWindow", "()V",
                        reinterpret_cast<void*>(&tv_n_destroy_native_window)),
            make_method("nLockCanvas", "(JLandroid/graphics/Canvas;Landroid/graphics/Rect;)Z",
                        reinterpret_cast<void*>(&tv_n_lock_canvas)),
            make_method("nUnlockCanvasAndPost", "(JLandroid/graphics/Canvas;)V",
                        reinterpret_cast<void*>(&tv_n_unlock_canvas_and_post)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(tv_cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        g_tv_native_window_fid = env->GetFieldID(tv_cls, "mNativeWindow", "J");
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(tv_cls);
    } else {
        env->ExceptionClear();
    }

    return true;
}

}  // namespace

bool register_surface_and_texture_natives(JNIEnv* env,
                                          const HwuiBridge* hwui_bridge,
                                          std::string* error) {
    g_hwui_bridge.store(hwui_bridge, std::memory_order_release);
    if (hwui_bridge && hwui_bridge->bound()) {
        artlet::gfx::HwuiSurfaceOps ops{};
        ops.create_host_surface = hwui_bridge->raw_create_host_surface();
        ops.resize_host_surface = hwui_bridge->raw_resize_host_surface();
        ops.destroy_host_surface = hwui_bridge->raw_destroy_host_surface();
        ops.get_host_surface_window = hwui_bridge->raw_get_host_surface_window();
        ops.find_surface_id_by_window = hwui_bridge->raw_find_surface_id_by_window();
        ops.publish_host_surface_rgba = hwui_bridge->raw_publish_host_surface_rgba();
        ops.create_java_surface_from_id = hwui_bridge->raw_create_java_surface_from_id();
        ops.get_native_surface_ptr_for_id = hwui_bridge->raw_get_native_surface_ptr_for_id();
        ops.get_host_surface_size = hwui_bridge->raw_get_host_surface_size();
        ops.is_host_surface_valid = hwui_bridge->raw_is_host_surface_valid();
        HostSurfaceRegistry::instance().set_hwui_ops(ops);
        hwui_bridge->set_texture_snapshot_callback(&hwui_texture_snapshot_callback, nullptr);
    }

    return register_surface_control(env, error) &&
           register_blast_buffer_queue(env, error) &&
           register_surface_texture(env, error) &&
           register_surface_extensions(env, error) &&
           register_texture_layer_and_view(env, error);
}

void shutdown_surface_and_texture_natives(JavaVM* vm) {
    if (auto* hwui = g_hwui_bridge.exchange(nullptr, std::memory_order_acq_rel)) {
        if (hwui->bound()) {
            hwui->set_texture_snapshot_callback(nullptr, nullptr);
        }
    }
    HostSurfaceTextureRegistry::instance().reset_for_teardown();
    HostSurfaceRegistry::instance().reset_for_teardown();
    HostSurfaceRegistry::instance().clear_hwui_ops();

    JNIEnv* env = nullptr;
    if (vm && vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        env = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_st_jni_mu);
        if (env && g_st_jni.cls) {
            env->DeleteGlobalRef(g_st_jni.cls);
        }
        g_st_jni = {};
    }
    {
        std::unordered_map<jlong, jlong> stale;
        {
            std::lock_guard<std::mutex> lock(g_tv_lock_mu);
            stale.swap(g_tv_locked_surface_ptrs);
        }
        if (env && g_surface_cls_global && g_surface_release_mid) {
            for (const auto& [_, locked_ptr] : stale) {
                if (locked_ptr != 0) {
                    env->CallStaticVoidMethod(g_surface_cls_global, g_surface_release_mid, locked_ptr);
                    if (env->ExceptionCheck()) env->ExceptionClear();
                }
            }
        }
    }
    if (env && g_surface_cls_global) {
        env->DeleteGlobalRef(g_surface_cls_global);
    }
    if (env && g_surf_ext_cls) {
        env->DeleteGlobalRef(g_surf_ext_cls);
    }
    g_surface_cls_global = nullptr;
    g_surf_ext_cls = nullptr;
    g_surf_ext_release_mid = nullptr;
    g_tv_native_window_fid = nullptr;
}

}  // namespace artlet::runtime::art
