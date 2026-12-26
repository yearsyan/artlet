#include "platform/app_paths.hpp"
#include "platform/documents.hpp"
#include "platform/frame_timer.hpp"
#include "platform/startup_trace.hpp"
#include "platform/system_properties.hpp"
#include "platform/thread_scheduling.hpp"
#include "runtime/art_jni.hpp"
#include "runtime/camera/camera_frame_router.hpp"
#include "runtime/camera/camera_frame_source.hpp"
#include "runtime/camera/camera_metadata.hpp"
#include "runtime/capability_jni.hpp"
#include "runtime/media/image_reader_queue.hpp"

#include "graphics/file_dialog.hpp"
#include "graphics/frame_telemetry.hpp"
#include "graphics/host_egl.hpp"
#include "graphics/host_surface_registry.hpp"
#include "graphics/host_vsync.hpp"
#include "graphics/vulkan_capabilities.hpp"
#include "graphics/webview_functor.hpp"
#include "runtime/opengl_jni.hpp"
#include "runtime/surface_control_jni.hpp"
#include "shell/shell_host.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <iterator>
#include <limits>
#include <mutex>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include "runtime/darwin_os.hpp"
#include "runtime/file_observer_darwin.hpp"
#endif

namespace artlet::runtime {
namespace art {
namespace {

// Active ArtRuntimeBackend instance bound to the process-wide Host ART VM.
std::atomic<ArtRuntimeBackend*> g_active_backend{nullptr};

// Host ART no-op bindings for android.os.Trace (not registered by AOSP HostRuntime.cpp).
// Note: nativeIsTagEnabled and nativeTraceEnd are @CriticalNative on Android 17, so they
// omit JNIEnv* and jclass parameters in the Host ART ABI.
jboolean trace_is_tag_enabled(jlong /*tag*/) { return JNI_FALSE; }
void trace_end(jlong /*tag*/) {}
void trace_set_bool(JNIEnv*, jclass, jboolean) {}
void trace_void_0(JNIEnv*, jclass) {}
void trace_counter(JNIEnv*, jclass, jlong, jstring, jlong) {}
void trace_begin_or_instant(JNIEnv*, jclass, jlong, jstring) {}
void trace_async(JNIEnv*, jclass, jlong, jstring, jint) {}
void trace_async_track_begin(JNIEnv*, jclass, jlong, jstring, jstring, jint) {}
void trace_instant_track(JNIEnv*, jclass, jlong, jstring, jstring) {}

JNINativeMethod make_jni_method(const char* name, const char* sig, void* fn) {
    return JNINativeMethod{const_cast<char*>(name), const_cast<char*>(sig), fn};
}

bool register_android_os_trace_stubs(JNIEnv* env, std::string* error) {
    jclass trace_cls = env->FindClass("android/os/Trace");
    if (!trace_cls) {
        env->ExceptionClear();
        return true;  // Bare libcore runtime pack without framework.jar.
    }
    const JNINativeMethod kTraceMethods[] = {
        make_jni_method("nativeIsTagEnabled", "(J)Z", reinterpret_cast<void*>(&trace_is_tag_enabled)),
        make_jni_method("nativeSetAppTracingAllowed", "(Z)V", reinterpret_cast<void*>(&trace_set_bool)),
        make_jni_method("nativeSetTracingEnabled", "(Z)V", reinterpret_cast<void*>(&trace_set_bool)),
        make_jni_method("nativeRegisterWithPerfetto", "()V", reinterpret_cast<void*>(&trace_void_0)),
        make_jni_method("nativeTraceCounter", "(JLjava/lang/String;J)V", reinterpret_cast<void*>(&trace_counter)),
        make_jni_method("nativeTraceBegin", "(JLjava/lang/String;)V",
                        reinterpret_cast<void*>(&trace_begin_or_instant)),
        make_jni_method("nativeTraceEnd", "(J)V", reinterpret_cast<void*>(&trace_end)),
        make_jni_method("nativeAsyncTraceBegin", "(JLjava/lang/String;I)V", reinterpret_cast<void*>(&trace_async)),
        make_jni_method("nativeAsyncTraceEnd", "(JLjava/lang/String;I)V", reinterpret_cast<void*>(&trace_async)),
        make_jni_method("nativeAsyncTraceForTrackBegin", "(JLjava/lang/String;Ljava/lang/String;I)V",
                        reinterpret_cast<void*>(&trace_async_track_begin)),
        make_jni_method("nativeAsyncTraceForTrackEnd", "(JLjava/lang/String;I)V",
                        reinterpret_cast<void*>(&trace_async)),
        make_jni_method("nativeInstant", "(JLjava/lang/String;)V",
                        reinterpret_cast<void*>(&trace_begin_or_instant)),
        make_jni_method("nativeInstantForTrack", "(JLjava/lang/String;Ljava/lang/String;)V",
                        reinterpret_cast<void*>(&trace_instant_track)),
    };
    if (env->RegisterNatives(trace_cls, kTraceMethods,
                             static_cast<jint>(sizeof(kTraceMethods) / sizeof(kTraceMethods[0]))) != JNI_OK) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "failed to register android.os.Trace host stubs";
        return false;
    }
    return true;
}

// Host ART JNI bindings for android.view.DisplayEventReceiver bridging into HostVsyncScheduler
// so Android's real Choreographer receives live software VSYNC pulses without SurfaceFlinger.
struct VsyncBindings {
    JavaVM* vm = nullptr;
    jclass cls = nullptr;
    jmethodID init = nullptr;
    jmethodID schedule = nullptr;
    jmethodID latest = nullptr;
    jmethodID dispose = nullptr;
};

std::mutex g_vsync_mu;
VsyncBindings g_vsync;

// A finalizer can race VM teardown. Take a local reference under the lock
// and release the lock before calling Java, which can re-enter this bridge.
class VsyncCall {
public:
    explicit VsyncCall(JNIEnv* caller) : env(caller) {
        std::lock_guard lock(g_vsync_mu);
        if (!g_vsync.cls) return;
        if (!env && g_vsync.vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
            return;
        }
        methods = g_vsync;
        methods.cls = static_cast<jclass>(env->NewLocalRef(g_vsync.cls));
        if (!methods.cls) env->ExceptionClear();
    }

    ~VsyncCall() {
        if (methods.cls) env->DeleteLocalRef(methods.cls);
    }

    JNIEnv* env;
    VsyncBindings methods;
};

void der_finalizer(void* ptr) {
    if (!ptr) return;
    VsyncCall call(nullptr);
    const auto& m = call.methods;
    if (m.cls) {
        call.env->CallStaticVoidMethod(m.cls, m.dispose, reinterpret_cast<jlong>(ptr));
        if (call.env->ExceptionCheck()) call.env->ExceptionClear();
    }
}

jlong der_native_init(JNIEnv* env, jclass, jobject receiver_ref, jobject vsync_data_ref,
                      jobject /*msg_queue*/, jint /*event_reg*/, jlong /*layer_handle*/) {
    VsyncCall call(env);
    const auto& m = call.methods;
    if (m.cls) {
        jlong handle = env->CallStaticLongMethod(m.cls, m.init, receiver_ref, vsync_data_ref);
        if (!env->ExceptionCheck() && handle != 0) return handle;
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    return 1;
}

jlong der_native_get_finalizer(JNIEnv*, jclass) {
    return reinterpret_cast<jlong>(&der_finalizer);
}

void der_native_schedule_vsync(JNIEnv* env, jclass, jlong handle) {
    VsyncCall call(env);
    const auto& m = call.methods;
    if (m.cls) {
        env->CallStaticVoidMethod(m.cls, m.schedule, handle);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
}

jobject der_native_get_latest_vsync(JNIEnv* env, jclass, jlong handle) {
    VsyncCall call(env);
    const auto& m = call.methods;
    if (m.cls) {
        jobject data = env->CallStaticObjectMethod(m.cls, m.latest, handle);
        if (!env->ExceptionCheck()) return data;
        env->ExceptionClear();
    }
    return nullptr;
}

bool register_display_event_receiver_stubs(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/view/DisplayEventReceiver");
    if (!cls) {
        env->ExceptionClear();
        return true;  // Bare libcore runtime pack without framework.jar.
    }

    // Bind HostVsyncScheduler if artlet-framework.jar is on the bootclasspath.
    jclass vsync_cls = env->FindClass("dev/artlet/window/HostVsyncScheduler");
    if (vsync_cls && !env->ExceptionCheck()) {
        jmethodID reg_mid = env->GetStaticMethodID(
            vsync_cls, "registerReceiver",
            "(Ljava/lang/ref/WeakReference;Ljava/lang/ref/WeakReference;)J");
        jmethodID sched_mid = env->GetStaticMethodID(vsync_cls, "scheduleVsync", "(J)V");
        jmethodID latest_mid = env->GetStaticMethodID(
            vsync_cls, "getLatestVsyncEventData", "(J)Ljava/lang/Object;");
        jmethodID disp_mid = env->GetStaticMethodID(vsync_cls, "disposeReceiver", "(J)V");
        if (reg_mid && sched_mid && latest_mid && disp_mid && !env->ExceptionCheck()) {
            JavaVM* vm = nullptr;
            env->GetJavaVM(&vm);
            auto global = static_cast<jclass>(env->NewGlobalRef(vsync_cls));
            if (!global) {
                env->ExceptionClear();
                if (error) *error = "failed to retain HostVsyncScheduler";
                return false;
            }
            std::lock_guard lock(g_vsync_mu);
            g_vsync = {vm, global, reg_mid, sched_mid, latest_mid, disp_mid};
        } else if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }

    const JNINativeMethod kMethods[] = {
        make_jni_method("nativeInit",
                        "(Ljava/lang/ref/WeakReference;Ljava/lang/ref/WeakReference;"
                        "Landroid/os/MessageQueue;IJ)J",
                        reinterpret_cast<void*>(&der_native_init)),
        make_jni_method("nativeGetDisplayEventReceiverFinalizer", "()J",
                        reinterpret_cast<void*>(&der_native_get_finalizer)),
        make_jni_method("nativeScheduleVsync", "(J)V",
                        reinterpret_cast<void*>(&der_native_schedule_vsync)),
        make_jni_method("nativeGetLatestVsyncEventData",
                        "(J)Landroid/view/DisplayEventReceiver$VsyncEventData;",
                        reinterpret_cast<void*>(&der_native_get_latest_vsync)),
    };
    if (env->RegisterNatives(cls, kMethods,
                             static_cast<jint>(sizeof(kMethods) / sizeof(kMethods[0]))) != JNI_OK) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "failed to register android.view.DisplayEventReceiver host stubs";
        return false;
    }
    return true;
}

// Host APKs are ordinary files, never Incremental FS mounts. Returning no
// IncFS metadata lets AOSP try the sidecar and embedded APK signing schemes.
jboolean incremental_not_supported(JNIEnv*, jclass) { return JNI_FALSE; }
jboolean incremental_path(JNIEnv*, jclass, jstring) { return JNI_FALSE; }
jboolean incremental_fd(JNIEnv*, jclass, jint) { return JNI_FALSE; }
jbyteArray incremental_file_signature(JNIEnv*, jclass, jstring) {
    return nullptr;
}

bool register_incremental_manager(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/os/incremental/IncrementalManager");
    if (!cls) {
        env->ExceptionClear();  // A bare libcore pack has no framework.
        return true;
    }
    const JNINativeMethod methods[] = {
        make_jni_method("nativeIsEnabled", "()Z", reinterpret_cast<void*>(&incremental_not_supported)),
        make_jni_method("nativeIsV2Available", "()Z", reinterpret_cast<void*>(&incremental_not_supported)),
        make_jni_method("nativeIsIncrementalPath", "(Ljava/lang/String;)Z", reinterpret_cast<void*>(&incremental_path)),
        make_jni_method("nativeIsIncrementalFd", "(I)Z", reinterpret_cast<void*>(&incremental_fd)),
        make_jni_method("nativeUnsafeGetFileSignature", "(Ljava/lang/String;)[B",
                        reinterpret_cast<void*>(&incremental_file_signature)),
    };
    if (env->RegisterNatives(cls, methods, static_cast<jint>(std::size(methods))) != JNI_OK) {
        env->ExceptionClear();
        if (error) *error = "failed to register IncrementalManager host file lookup";
        return false;
    }
    return true;
}

// PerformanceHintManager reports unsupported (-1 ns preferred rate, null hint sessions)
// so games and rendering engines degrade cleanly without an ADPF power HAL.
jlong perf_hint_acquire_manager(JNIEnv*, jclass) { return 1; }
jlong perf_hint_preferred_rate(JNIEnv*, jclass, jlong) { return -1; }
jlong perf_hint_create_session(JNIEnv*, jclass, jlong, jintArray, jlong) { return 0; }
void perf_hint_close_session(JNIEnv*, jclass, jlong) {}
void perf_hint_update_target(JNIEnv*, jclass, jlong, jlong) {}
void perf_hint_report_duration1(JNIEnv*, jclass, jlong, jlong) {}
void perf_hint_report_duration4(JNIEnv*, jclass, jlong, jlong, jlong, jlong, jlong) {}
void perf_hint_send_hint(JNIEnv*, jclass, jlong, jint) {}
void perf_hint_set_threads(JNIEnv*, jclass, jlong, jintArray) {}
jintArray perf_hint_get_threads(JNIEnv* env, jclass, jlong) { return env->NewIntArray(0); }
void perf_hint_set_power_eff(JNIEnv*, jclass, jlong, jboolean) {}

bool register_performance_hint_manager(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/os/PerformanceHintManager");
    if (!cls) {
        env->ExceptionClear();
        return true;
    }
    const JNINativeMethod candidates[] = {
        make_jni_method("nativeAcquireManager", "()J",
                        reinterpret_cast<void*>(&perf_hint_acquire_manager)),
        make_jni_method("nativeGetPreferredUpdateRateNanos", "(J)J",
                        reinterpret_cast<void*>(&perf_hint_preferred_rate)),
        make_jni_method("nativeCreateSession", "(J[IJ)J",
                        reinterpret_cast<void*>(&perf_hint_create_session)),
        make_jni_method("nativeCloseSession", "(J)V",
                        reinterpret_cast<void*>(&perf_hint_close_session)),
        make_jni_method("nativeUpdateTargetWorkDuration", "(JJ)V",
                        reinterpret_cast<void*>(&perf_hint_update_target)),
        make_jni_method("nativeReportActualWorkDuration", "(JJ)V",
                        reinterpret_cast<void*>(&perf_hint_report_duration1)),
        make_jni_method("nativeReportActualWorkDuration", "(JJJJJ)V",
                        reinterpret_cast<void*>(&perf_hint_report_duration4)),
        make_jni_method("nativeSendHint", "(JI)V",
                        reinterpret_cast<void*>(&perf_hint_send_hint)),
        make_jni_method("nativeSetThreads", "(J[I)V",
                        reinterpret_cast<void*>(&perf_hint_set_threads)),
        make_jni_method("nativeGetThreadIds", "(J)[I",
                        reinterpret_cast<void*>(&perf_hint_get_threads)),
        make_jni_method("nativeSetPreferPowerEfficiency", "(JZ)V",
                        reinterpret_cast<void*>(&perf_hint_set_power_eff)),
    };
    std::vector<JNINativeMethod> present;
    for (const auto& m : candidates) {
        if (env->GetStaticMethodID(cls, m.name, m.signature) != nullptr) {
            present.push_back(m);
        } else {
            env->ExceptionClear();
        }
    }
    if (!present.empty() &&
        env->RegisterNatives(cls, present.data(), static_cast<jint>(present.size())) != JNI_OK) {
        env->ExceptionClear();
        if (error) *error = "failed to register PerformanceHintManager host stubs";
        return false;
    }
    return true;
}

jstring activity_get_dl_warning(JNIEnv*, jobject) {
    return nullptr;
}

bool register_activity_host_stubs(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/app/Activity");
    if (!cls) {
        env->ExceptionClear();
        return true;  // Bare libcore runtime pack without framework.jar.
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("getDlWarning", "()Ljava/lang/String;",
                        reinterpret_cast<void*>(&activity_get_dl_warning)),
    };
    if (env->RegisterNatives(cls, kMethods,
                             static_cast<jint>(sizeof(kMethods) / sizeof(kMethods[0]))) != JNI_OK) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "failed to register android.app.Activity host stubs";
        return false;
    }
    return true;
}

jint process_get_thread_priority(JNIEnv* env, jclass, jint tid) {
    int nice = 0;
    const int err = threads::get_thread_nice(tid, nice);
    if (err == 0) return nice;
    jclass ex = env->FindClass(err == ESRCH ? "java/lang/IllegalArgumentException"
                                           : "java/lang/SecurityException");
    if (ex) env->ThrowNew(ex, err == ESRCH ? "Given thread does not exist"
                                           : "Cannot inspect thread priority outside guest process");
    return 0;
}

void process_set_thread_priority_native(JNIEnv* env, jclass, jint tid, jint pri) {
    const int err = threads::set_thread_nice(tid, pri);
    if (err == 0) return;
    if (err == EINVAL || err == ESRCH) {
        jclass ex = env->FindClass("java/lang/IllegalArgumentException");
        if (ex) env->ThrowNew(ex, err == ESRCH ? "Given thread does not exist" : "Invalid thread priority");
        return;
    }
    jclass ex = env->FindClass("java/lang/SecurityException");
    if (ex) env->ThrowNew(ex, "Cannot set thread priority");
}

void process_send_signal(JNIEnv* env, jclass, jint pid, jint sig) {
#if defined(__linux__)
    // Never signal unrelated host processes or process groups.
    if (pid <= 0 || pid != static_cast<jint>(::getpid()) || sig <= 0) {
        return;
    }
    // Android uses SIGQUIT to request an ANR trace dump, not a core-dumping host crash.
    if (sig == SIGQUIT) {
        std::fprintf(stderr, "[Artlet] Ignored guest Process.sendSignal(self, SIGQUIT).\n");
        return;
    }
    auto* backend = g_active_backend.load(std::memory_order_acquire);
    if (backend && backend->is_standalone_process()) {
        // A self-termination request from onDestroy must not interrupt the
        // CLI's already running lifecycle, GPU and JavaVM teardown.
        if (backend->cli_stopping()) return;
        if (sig == SIGKILL || sig == SIGTERM || sig == SIGINT) {
            ::kill(static_cast<pid_t>(pid), static_cast<int>(sig));
        }
        return;
    }
    // In embedded library mode, never terminate the hosting OS process; request graceful stop instead.
    if (sig == SIGKILL || sig == SIGTERM || sig == SIGINT) {
        std::fprintf(stderr,
                     "[Artlet] Guest invoked Process.sendSignal(self, %d) in embedded mode; "
                     "requesting graceful runtime stop.\n",
                     static_cast<int>(sig));
        if (env) {
            jclass boot = env->FindClass("dev/artlet/bootstrap/ArtletBootstrap");
            if (boot && !env->ExceptionCheck()) {
                jmethodID stop_mid = env->GetStaticMethodID(boot, "requestStop", "()V");
                if (stop_mid && !env->ExceptionCheck()) {
                    env->CallStaticVoidMethod(boot, stop_mid);
                }
                env->DeleteLocalRef(boot);
            }
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
    }
#else
    (void)env;
    (void)pid;
    (void)sig;
#endif
}

jint thread_set_niceness0(JNIEnv* env, jobject java_thread, jint new_niceness) {
    if (new_niceness < -20 || new_niceness > 19) {
        return EINVAL;
    }
    bool is_self = false;
    jclass thr_cls = env->FindClass("java/lang/Thread");
    if (thr_cls) {
        jmethodID cur_mid = env->GetStaticMethodID(thr_cls, "currentThread", "()Ljava/lang/Thread;");
        if (cur_mid && !env->ExceptionCheck()) {
            jobject cur_thr = env->CallStaticObjectMethod(thr_cls, cur_mid);
            if (cur_thr && !env->ExceptionCheck()) {
                is_self = env->IsSameObject(cur_thr, java_thread) == JNI_TRUE;
            }
            if (cur_thr) env->DeleteLocalRef(cur_thr);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(thr_cls);
    }
    // Peer calls go through Process.setThreadPriorityNative with a kernel TID.
    // The Java Thread object alone does not identify a platform thread here.
    return is_self ? threads::set_thread_nice(0, new_niceness) : EACCES;
}

bool register_process_host_stubs(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/os/Process");
    if (!cls) {
        env->ExceptionClear();
        return true;  // Bare libcore runtime pack without framework.jar.
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("getThreadPriority", "(I)I",
                        reinterpret_cast<void*>(&process_get_thread_priority)),
        make_jni_method("setThreadPriorityNative", "(II)V",
                        reinterpret_cast<void*>(&process_set_thread_priority_native)),
        make_jni_method("sendSignal", "(II)V",
                        reinterpret_cast<void*>(&process_send_signal)),
        make_jni_method("sendSignalQuiet", "(II)V",
                        reinterpret_cast<void*>(&process_send_signal)),
    };
    if (env->RegisterNatives(cls, kMethods,
                             static_cast<jint>(sizeof(kMethods) / sizeof(kMethods[0]))) != JNI_OK) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "failed to register android.os.Process host stubs";
        return false;
    }

    // Override Thread.setNiceness0(int) so Process.setThreadPriority(int) uses the same
    // consistent unprivileged host policy as Process.getThreadPriority(int).
    jclass thr_cls = env->FindClass("java/lang/Thread");
    if (thr_cls) {
        const JNINativeMethod kThrMethods[] = {
            make_jni_method("setNiceness0", "(I)I",
                            reinterpret_cast<void*>(&thread_set_niceness0)),
        };
        if (env->RegisterNatives(thr_cls, kThrMethods, 1) != JNI_OK) {
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
        env->DeleteLocalRef(thr_cls);
    }
    return true;
}

jlong hro_create_observer(JNIEnv* env, jclass, jobject, jboolean) {
    // Allocate a genuine AOSP android::VirtualLightRefBase inside libhwui_artlet.so via
    // CanvasProperty.nCreateFloat(0.0f) so com.android.internal.util.VirtualRefBasePtr's
    // nIncStrong/nDecStrong operate on an authentic VirtualLightRefBase compiled with the
    // same AOSP headers and allocator (zero C++ UB). Frame metrics are never attached to a
    // ThreadedRenderer in software rendering mode.
    jclass cp_cls = env->FindClass("android/graphics/CanvasProperty");
    if (!cp_cls) {
        env->ExceptionClear();
        return 0;
    }
    jmethodID mid = env->GetStaticMethodID(cp_cls, "nCreateFloat", "(F)J");
    jlong ptr = 0;
    if (mid && !env->ExceptionCheck()) {
        ptr = env->CallStaticLongMethod(cp_cls, mid, static_cast<jfloat>(0.0f));
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        ptr = 0;
    }
    env->DeleteLocalRef(cp_cls);
    return ptr;
}

jint hro_get_next_buffer(JNIEnv*, jclass, jlong, jlongArray) {
    return -1;
}

bool register_hardware_renderer_observer_stubs(JNIEnv* env, std::string* error) {
    jclass cls = env->FindClass("android/graphics/HardwareRendererObserver");
    if (!cls) {
        env->ExceptionClear();
        return true;  // Bare libcore runtime pack without framework.jar.
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("nCreateObserver", "(Ljava/lang/ref/WeakReference;Z)J",
                        reinterpret_cast<void*>(&hro_create_observer)),
        make_jni_method("nGetNextBuffer", "(J[J)I",
                        reinterpret_cast<void*>(&hro_get_next_buffer)),
    };
    if (env->RegisterNatives(cls, kMethods,
                             static_cast<jint>(sizeof(kMethods) / sizeof(kMethods[0]))) != JNI_OK) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "failed to register HardwareRendererObserver host stubs";
        return false;
    }
    return true;
}

void native_bridge_on_ready(JNIEnv* env, jclass, jstring pkg, jstring act, jstring label) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_ready(to_string(env, pkg), to_string(env, act), to_string(env, label));
    }
}

jboolean native_bridge_wants_app_icon(JNIEnv*, jclass) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    return (b && b->wants_app_icon()) ? JNI_TRUE : JNI_FALSE;
}

void native_bridge_set_app_icon(JNIEnv* env, jclass, jint width, jint height, jbyteArray rgba_arr) {
    if (!rgba_arr || width <= 0 || height <= 0 || width > 1024 || height > 1024) return;
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    const jsize len = env->GetArrayLength(rgba_arr);
    if (len < 0 || static_cast<size_t>(len) != expected) return;
    std::vector<uint8_t> rgba(expected);
    env->GetByteArrayRegion(rgba_arr, 0, len, reinterpret_cast<jbyte*>(rgba.data()));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_set_app_icon(static_cast<uint32_t>(width),
                                static_cast<uint32_t>(height),
                                std::move(rgba));
    }
}

void native_bridge_on_error(JNIEnv* env, jclass, jstring msg) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_error(to_string(env, msg));
    }
}

void native_bridge_on_runtime_error(JNIEnv* env, jclass, jstring source, jstring detail) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_runtime_error(to_string(env, source), to_string(env, detail));
    }
}

void native_bridge_on_activity_changed(JNIEnv* env, jclass, jstring top_act, jstring stack_json) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_activity_changed(to_string(env, top_act), to_string(env, stack_json));
    }
}

// Bitmap.copyPixelsToBuffer writes directly into a checked-out host frame.
// Transparent pixels still take Android's getPixels() path for exact rounding.
jint native_bridge_commit_bitmap(JNIEnv* env, jclass, jobject bitmap, jint width, jint height,
                                 jint layout, jstring tree_json, jlong committed_seq) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    if (!b || !bitmap || width <= 0 || height <= 0 || width > 8192 || height > 8192) return 0;
    if (layout != 1 && layout != 2) return -1;
    const size_t count = static_cast<size_t>(width) * height;
    if (count > INT32_MAX / 4) return 0;
    jclass cls = env->GetObjectClass(bitmap);
    if (!cls) return 0;
    auto copy = env->GetMethodID(cls, "copyPixelsToBuffer", "(Ljava/nio/Buffer;)V");
    env->DeleteLocalRef(cls);
    if (!copy) return 0;
    auto bytes = b->cpu_pixel_pool().acquire(count * 4);
    jobject buffer = env->NewDirectByteBuffer(bytes->data(), static_cast<jlong>(bytes->size()));
    if (!buffer) return 0;
    env->CallVoidMethod(bitmap, copy, buffer);
    env->DeleteLocalRef(buffer);
    if (env->ExceptionCheck()) return 0;

    if (!gfx::normalize_opaque_pixels(bytes->data(), count, layout == 2)) return -1;
    gfx::SharedFrame frame;
    frame.rgba = std::move(bytes);
    return b->on_java_commit_frame(std::move(frame), static_cast<uint32_t>(width),
                                   static_cast<uint32_t>(height), to_string(env, tree_json),
                                   committed_seq > 0 ? static_cast<uint64_t>(committed_seq) : 0u)
               ? 1 : 0;
}

jboolean native_bridge_commit_frame(JNIEnv* env,
                                    jclass,
                                    jintArray argb_array,
                                    jint width,
                                    jint height,
                                    jstring tree_json,
                                    jlong committed_seq) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    if (!b || !argb_array || width <= 0 || height <= 0 || width > 8192 || height > 8192) return JNI_FALSE;

    const size_t count = static_cast<size_t>(width) * height;
    if (count > static_cast<size_t>(env->GetArrayLength(argb_array))) return JNI_FALSE;
    auto bytes = b->cpu_pixel_pool().acquire(count * 4);
    // No locks, allocations or JNI calls while the bitmap array is pinned.
    auto* elems = static_cast<jint*>(env->GetPrimitiveArrayCritical(argb_array, nullptr));
    if (!elems) return JNI_FALSE;
    auto* dst = bytes->data();
    for (size_t i = 0; i < count; ++i) {
        const uint32_t argb = static_cast<uint32_t>(elems[i]);
        dst[4 * i]     = static_cast<uint8_t>(argb >> 16);
        dst[4 * i + 1] = static_cast<uint8_t>(argb >> 8);
        dst[4 * i + 2] = static_cast<uint8_t>(argb);
        dst[4 * i + 3] = static_cast<uint8_t>(argb >> 24);
    }
    env->ReleasePrimitiveArrayCritical(argb_array, elems, JNI_ABORT);
    gfx::SharedFrame frame;
    frame.rgba = std::move(bytes);
    return b->on_java_commit_frame(std::move(frame), static_cast<uint32_t>(width),
                                   static_cast<uint32_t>(height), to_string(env, tree_json),
                                   committed_seq > 0 ? static_cast<uint64_t>(committed_seq) : 0u)
               ? JNI_TRUE : JNI_FALSE;
}

void native_bridge_on_app_teardown_complete(JNIEnv* env, jclass, jstring remaining_threads) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_teardown_complete(to_string(env, remaining_threads));
    }
}

jboolean native_bridge_wake_inotify_fd(JNIEnv* env, jclass, jint fd, jstring wake_dir) {
#if defined(__linux__)
    if (fd < 3 || ::fcntl(fd, F_GETFD) < 0) return JNI_FALSE;
    int eof_pipe[2] = {-1, -1};
    if (::pipe2(eof_pipe, O_CLOEXEC) != 0) {
        return JNI_FALSE;
    }
    ::close(eof_pipe[1]);

    std::string dir = to_string(env, wake_dir);
    if (dir.empty()) {
        if (const char* tmp = std::getenv("TMPDIR"); tmp && *tmp) {
            dir = tmp;
        } else {
            dir = "/tmp";
        }
    }
    std::string tmpl = dir;
    if (!tmpl.empty() && tmpl.back() != '/') tmpl.push_back('/');
    tmpl += ".artlet-fo-wake-XXXXXX";
    std::vector<char> path_buf(tmpl.begin(), tmpl.end());
    path_buf.push_back('\0');

    int tmp_fd = ::mkstemp(path_buf.data());
    if (tmp_fd < 0 && dir != "/tmp") {
        std::string fallback = "/tmp/.artlet-fo-wake-XXXXXX";
        path_buf.assign(fallback.begin(), fallback.end());
        path_buf.push_back('\0');
        tmp_fd = ::mkstemp(path_buf.data());
    }
    if (tmp_fd < 0) {
        ::close(eof_pipe[0]);
        return JNI_FALSE;
    }
    int wd = ::inotify_add_watch(fd, path_buf.data(), IN_DELETE_SELF);
    if (wd < 0) {
        ::close(tmp_fd);
        ::unlink(path_buf.data());
        ::close(eof_pipe[0]);
        return JNI_FALSE;
    }
    // Atomically swap fd to the EOF pipe while the kernel still holds the inotify reference
    // for ObserverThread's active read(), preventing FD reuse until ObserverThread exits.
    int dup_rc = ::dup3(eof_pipe[0], fd, O_CLOEXEC);
    ::close(eof_pipe[0]);
    ::close(tmp_fd);
    ::unlink(path_buf.data());
    return dup_rc >= 0 ? JNI_TRUE : JNI_FALSE;
#elif defined(__APPLE__)
    return fd >= 0 && wake_file_observer(fd) ? JNI_TRUE : JNI_FALSE;
#else
    (void)env;
    (void)fd;
    (void)wake_dir;
    return JNI_FALSE;
#endif
}

void native_bridge_close_fd(JNIEnv*, jclass, jint fd) {
#if defined(__linux__)
    if (fd >= 3) {
        ::close(fd);
    }
#else
    (void)fd;
#endif
}

struct GpuSurfaceFrameCapture {
    std::mutex mu;
    int32_t width = 0;
    int32_t height = 0;
    uint64_t frame_number = 0;
    gfx::PixelPool pool;
    gfx::SharedFrame frame;
};

std::mutex g_gpu_surfaces_mu;
std::unordered_map<uint64_t, std::shared_ptr<GpuSurfaceFrameCapture>> g_gpu_surfaces;

// Child SurfaceView/BLAST invalidation hook forwarding into HostViewRoot on main Looper.
struct ChildSceneBindings {
    int wake_fd = -1;
    jlong pending_root = -1;
    JavaVM* vm = nullptr;
    jclass view_root_cls = nullptr;
    jmethodID on_child_updated_mid = nullptr;
    jclass child_layer_cls = nullptr;
    jmethodID child_layer_ctor = nullptr;
};

std::mutex g_child_scene_mu;
ChildSceneBindings g_child_scene;

// Keep the realtime Vulkan producer out of the ART mutator lock. A single
// outstanding wakeup covers all frames of a root until the Looper latches
// its latest buffer. Never coalesce a different root or a transaction.
jint native_vulkan_wake_fd(JNIEnv*, jclass, jboolean enable) {
    std::lock_guard lock(g_child_scene_mu);
    auto& scene = g_child_scene;
    if (!enable) {
        if (scene.wake_fd >= 0) ::close(scene.wake_fd);
        scene.wake_fd = -1;
        scene.pending_root = -1;
    }
#if defined(__APPLE__)
    else if (scene.wake_fd < 0) {
        scene.wake_fd = pal::create_frame_timer();
        if (scene.wake_fd >= 0 && gfx::FrameTelemetry::instance().enabled())
            std::fprintf(stderr, "[Artlet][Frame] Vulkan SurfaceView wake FD enabled\n");
    }
#endif
    return scene.wake_fd;
}

jlong native_consume_vulkan_frame(JNIEnv*, jclass) {
    std::lock_guard lock(g_child_scene_mu);
    pal::drain_frame_timer(g_child_scene.wake_fd);
    return std::exchange(g_child_scene.pending_root, -1);
}

void on_native_child_scene_invalidated(uint64_t root_sc_id, uint64_t surface_id, void* /*ud*/) {
    JavaVM* vm = nullptr;
    jclass cls = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_child_scene_mu);
        vm = g_child_scene.vm;
        cls = g_child_scene.view_root_cls;
        mid = g_child_scene.on_child_updated_mid;
    }
    if (!vm || !cls || !mid) return;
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
        if (surface_id) gfx::HostVsyncEngine::instance().note_child_update();
        env->CallStaticVoidMethod(cls, mid, static_cast<jlong>(root_sc_id),
                                  static_cast<jlong>(surface_id));
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
}

void on_vulkan_frame(uint64_t root, uint64_t surface, void* userdata) {
#if defined(__APPLE__)
    {
        std::lock_guard lock(g_child_scene_mu);
        auto& scene = g_child_scene;
        const bool queued = scene.pending_root == static_cast<jlong>(root);
        const bool wake = scene.wake_fd >= 0 && scene.pending_root < 0 &&
                          pal::arm_frame_timer(scene.wake_fd, pal::host_monotonic_ns());
        if (queued || wake) {
            scene.pending_root = static_cast<jlong>(root);
            gfx::HostVsyncEngine::instance().note_child_update();
            return;
        }
    }
#endif
    on_native_child_scene_invalidated(root, surface, userdata);
}

jobjectArray native_bridge_snapshot_composited_layers(JNIEnv* env, jclass, jlong root_sc_id) {
    jclass layer_cls = nullptr;
    jmethodID layer_ctor = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_child_scene_mu);
        layer_cls = g_child_scene.child_layer_cls;
        layer_ctor = g_child_scene.child_layer_ctor;
    }
    if (!layer_cls || !layer_ctor) return nullptr;

    const auto layers = artlet::gfx::HostSurfaceRegistry::instance().snapshot_composited_layers(
        root_sc_id > 0 ? static_cast<uint64_t>(root_sc_id) : 0u);
    if (layers.empty()) return nullptr;

    jobjectArray arr = env->NewObjectArray(static_cast<jsize>(layers.size()), layer_cls, nullptr);
    if (!arr) return nullptr;
    for (size_t i = 0; i < layers.size(); ++i) {
        const auto& l = layers[i];
        const jlong fnum = l.frame ? static_cast<jlong>(l.frame->frame_number) : 0;
        const jint fw = l.frame ? static_cast<jint>(l.frame->width) : 0;
        const jint fh = l.frame ? static_cast<jint>(l.frame->height) : 0;
        jobject obj = env->NewObject(
            layer_cls, layer_ctor,
            static_cast<jlong>(l.surface_id),
            static_cast<jlong>(fnum),
            static_cast<jfloat>(l.x),
            static_cast<jfloat>(l.y),
            static_cast<jfloat>(l.width),
            static_cast<jfloat>(l.height),
            l.has_crop ? JNI_TRUE : JNI_FALSE,
            static_cast<jint>(l.crop_l),
            static_cast<jint>(l.crop_t),
            static_cast<jint>(l.crop_r),
            static_cast<jint>(l.crop_b),
            static_cast<jfloat>(l.alpha),
            static_cast<jfloat>(l.corner_radius),
            static_cast<jint>(l.z_order),
            l.opaque ? JNI_TRUE : JNI_FALSE,
            l.has_bg_color ? JNI_TRUE : JNI_FALSE,
            static_cast<jint>(l.bg_color_argb),
            fw,
            fh,
            l.frame && l.frame->hardware_buffer ? JNI_TRUE : JNI_FALSE);
        if (obj) {
            env->SetObjectArrayElement(arr, static_cast<jsize>(i), obj);
            env->DeleteLocalRef(obj);
        }
    }
    return arr;
}

jintArray native_bridge_read_child_surface_argb(JNIEnv* env,
                                                jclass,
                                                jlong surface_id,
                                                jlong known_frame_num,
                                                jintArray reuse,
                                                jintArray out_wh) {
    if (surface_id <= 0) return nullptr;
    auto snap =
        artlet::gfx::HostSurfaceRegistry::instance().latest_frame(static_cast<uint64_t>(surface_id));
    if (!snap || snap->width <= 0 || snap->height <= 0) {
        return nullptr;
    }
    if (known_frame_num > 0 && static_cast<uint64_t>(known_frame_num) == snap->frame_number) {
        return nullptr;
    }
    const size_t px_count =
        static_cast<size_t>(snap->width) * static_cast<size_t>(snap->height);
    if (px_count > static_cast<size_t>(std::numeric_limits<jsize>::max()) ||
        (!snap->hardware_buffer && snap->rgba.size() < px_count * 4u)) return nullptr;
    const uint8_t* src = snap->hardware_buffer
        ? gfx::HostSurfaceRegistry::instance().read_buffer_pixels(snap->hardware_buffer.get()) : snap->rgba.data();
    if (!src) return nullptr;

    // A producer may have resized since Java took its layer snapshot.
    const auto count = static_cast<jsize>(px_count);
    jintArray arr = reuse && env->GetArrayLength(reuse) == count ? reuse : env->NewIntArray(count);
    if (!arr) return nullptr;
    // Only the color conversion runs inside this critical section.
    auto* argb = static_cast<jint*>(env->GetPrimitiveArrayCritical(arr, nullptr));
    if (!argb) return nullptr;
    for (size_t i = 0; i < px_count; ++i) {
        uint32_t r = src[i * 4 + 0];
        uint32_t g = src[i * 4 + 1];
        uint32_t b = src[i * 4 + 2];
        const uint32_t a = snap->opaque ? 255 : src[i * 4 + 3];
        // Android surfaces carry premultiplied RGBA. Bitmap.setPixels expects straight
        // ARGB and would otherwise multiply translucent pixels by alpha a second time.
        if (a != 255 && a != 0) {
            const auto straight = [a](uint32_t channel) {
                return std::min(255u, (channel * 255u + a / 2u) / a);
            };
            r = straight(r);
            g = straight(g);
            b = straight(b);
        }
        argb[i] = static_cast<jint>((a << 24) | (r << 16) | (g << 8) | b);
    }
    env->ReleasePrimitiveArrayCritical(arr, argb, 0);
    if (startup::enabled() && !startup::read_child) {
        startup::read_child = true;
        startup::mark("child_read");
    }
    if (out_wh && env->GetArrayLength(out_wh) >= 2) {
        jint wh[2] = {static_cast<jint>(snap->width), static_cast<jint>(snap->height)};
        env->SetIntArrayRegion(out_wh, 0, 2, wh);
    }
    return arr;
}

void on_gpu_surface_frame(const uint8_t* rgba_pixels,
                          int32_t width,
                          int32_t height,
                          int32_t stride_bytes,
                          uint64_t frame_number,
                          void* userdata) {
    auto* cap = static_cast<GpuSurfaceFrameCapture*>(userdata);
    if (!cap || !rgba_pixels || width <= 0 || height <= 0 || stride_bytes < width * 4) return;
    std::lock_guard<std::mutex> lock(cap->mu);
    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    auto storage = cap->pool.acquire(row_bytes * static_cast<size_t>(height));
    auto& rgba = *storage;
    if (row_bytes == static_cast<size_t>(stride_bytes)) {
        std::memcpy(rgba.data(), rgba_pixels, rgba.size());
    } else {
        for (int32_t y = 0; y < height; ++y) {
            std::memcpy(rgba.data() + static_cast<size_t>(y) * row_bytes,
                        rgba_pixels + static_cast<size_t>(y) * stride_bytes, row_bytes);
        }
    }
    cap->width = width;
    cap->height = height;
    cap->frame = {};
    cap->frame.rgba = std::move(storage);
    cap->frame_number = frame_number;
}

#if defined(__APPLE__)
void on_metal_frame(void* texture, void* ready, uint64_t number, void* userdata) {
    auto* cap = static_cast<GpuSurfaceFrameCapture*>(userdata);
    auto image = std::make_shared<gfx::MetalFrame>(texture, ready);
    std::lock_guard<std::mutex> lock(cap->mu);
    cap->width = static_cast<int32_t>(image->width());
    cap->height = static_cast<int32_t>(image->height());
    cap->frame = {};
    cap->frame.metal = std::move(image);
    cap->frame_number = number;
}
#elif defined(__linux__)
int32_t on_egl_frame(void* display, void* image, void* sync, int32_t width, int32_t height,
                     uint64_t number, void* userdata) {
    auto* cap = static_cast<GpuSurfaceFrameCapture*>(userdata);
    if (!cap || !image || display != gfx::WindowImage::sdl_display.load() ||
        width <= 0 || height <= 0) return 0;
    auto snapshot = std::make_shared<gfx::WindowImage>();
    snapshot->display = display;
    snapshot->width = width;
    snapshot->height = height;
    snapshot->buffer = gfx::HostEglLayer::instance().adopt_window_image(
            display, image, sync, snapshot->width, snapshot->height);
    if (!snapshot->buffer) return -1;
    std::lock_guard lock(cap->mu);
    cap->width = width;
    cap->height = height;
    cap->frame = {};
    cap->frame.window_image = std::move(snapshot);
    cap->frame_number = number;
    return 1;
}

int32_t on_dmabuf_frame(int dmabuf_fd,
                        int sync_fd,
                        int32_t width,
                        int32_t height,
                        uint32_t drm_fourcc,
                        uint32_t stride,
                        uint32_t offset,
                        uint64_t drm_modifier,
                        uint64_t number,
                        void* userdata) {
    auto* cap = static_cast<GpuSurfaceFrameCapture*>(userdata);
    if (!cap || dmabuf_fd < 0 || width <= 0 || height <= 0 || stride == 0) return 0;
    gfx::DmaBufDescriptor desc{};
    desc.dmabuf_fd = dmabuf_fd;
    desc.sync_fd = sync_fd;
    desc.width = static_cast<uint32_t>(width);
    desc.height = static_cast<uint32_t>(height);
    desc.drm_fourcc = drm_fourcc;
    desc.stride = stride;
    desc.offset = offset;
    desc.drm_modifier = drm_modifier;
    auto image = std::make_shared<gfx::DmaBufFrame>(desc);
    if (!image->valid()) return 0;
    std::lock_guard<std::mutex> lock(cap->mu);
    cap->width = width;
    cap->height = height;
    cap->frame = {};
    cap->frame.dmabuf = std::move(image);
    cap->frame_number = number;
    return 1;
}
#endif

jobject native_bridge_create_gpu_surface(JNIEnv* env, jclass, jint width, jint height,
                                         jlongArray out_surface_id) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    if (!b || !b->hwui_bridge().bound() || width <= 0 || height <= 0) {
        return nullptr;
    }
    auto capture = std::make_shared<GpuSurfaceFrameCapture>();
    void* java_surface = nullptr;
    uint64_t surf_id = 0;
    if (!b->hwui_bridge().create_host_surface(env, static_cast<int32_t>(width),
                                              static_cast<int32_t>(height),
                                              &on_gpu_surface_frame, capture.get(),
                                              &java_surface, &surf_id) ||
        !java_surface) {
        return nullptr;
    }
#if defined(__APPLE__)
    const char* disabled = std::getenv("ARTLET_DISABLE_IOSURFACE");
    if (!disabled || std::strcmp(disabled, "1") != 0) {
        b->hwui_bridge().set_metal_callback(surf_id, on_metal_frame);
    }
#elif defined(__linux__)
    if (gfx::WindowImage::sdl_display.load()) {
        b->hwui_bridge().set_egl_callback(surf_id, on_egl_frame);
    } else if (gfx::GraphicsPolicy::instance().dmabuf && gfx::DmaBufFrame::window_compatible() &&
               gfx::DmaBufFrame::supported()) {
        b->hwui_bridge().set_dmabuf_callback(surf_id, on_dmabuf_frame,
            [](auto... args) { on_dmabuf_frame(args...); });
    }
#endif
    {
        std::lock_guard<std::mutex> lock(g_gpu_surfaces_mu);
        g_gpu_surfaces.emplace(surf_id, std::move(capture));
    }
    if (out_surface_id && env->GetArrayLength(out_surface_id) >= 1) {
        jlong jid = static_cast<jlong>(surf_id);
        env->SetLongArrayRegion(out_surface_id, 0, 1, &jid);
    }
    return static_cast<jobject>(java_surface);
}

jboolean native_bridge_resize_gpu_surface(JNIEnv*, jclass, jlong surface_id, jint width, jint height) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    if (!b || !b->hwui_bridge().bound() || surface_id <= 0 || width <= 0 || height <= 0) {
        return JNI_FALSE;
    }
    return b->hwui_bridge().resize_host_surface(static_cast<uint64_t>(surface_id),
                                                static_cast<int32_t>(width),
                                                static_cast<int32_t>(height))
               ? JNI_TRUE
               : JNI_FALSE;
}

void native_bridge_destroy_gpu_surface(JNIEnv*, jclass, jlong surface_id) {
    if (surface_id <= 0) return;
    // Atomically claim the capture entry BEFORE destroying the native surface so only one
    // destroyer runs detachAndAbandon() while retaining `capture` alive across any in-flight
    // frame callback.
    std::shared_ptr<GpuSurfaceFrameCapture> capture;
    {
        std::lock_guard<std::mutex> lock(g_gpu_surfaces_mu);
        auto it = g_gpu_surfaces.find(static_cast<uint64_t>(surface_id));
        if (it == g_gpu_surfaces.end()) {
            return;
        }
        capture = std::move(it->second);
        g_gpu_surfaces.erase(it);
    }
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->hwui_bridge().destroy_host_surface(static_cast<uint64_t>(surface_id));
    }
}

jintArray vulkan_features(JNIEnv* env, jclass) {
    const auto& caps = gfx::vulkan_capabilities();
    if (caps.hardware_level < 0) return nullptr;
    const jint features[] = {static_cast<jint>(caps.api_version), caps.hardware_level};
    auto result = env->NewIntArray(2);
    if (result) env->SetIntArrayRegion(result, 0, 2, features);
    return result;
}

void set_required_gles(JNIEnv*, jclass, jint version) {
    gfx::HostEglLayer::instance().set_required_gles(version);
}

void set_application_target_sdk(JNIEnv*, jclass, jint version) {
    artlet::platform::set_application_target_sdk(version);
}

jboolean native_bridge_webview_draw_available(JNIEnv*, jclass) {
    return gfx::webview::supported() ? JNI_TRUE : JNI_FALSE;
}

jboolean native_bridge_is_gpu_renderer_selected(JNIEnv*, jclass) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    return (b && b->is_gpu_renderer_selected()) ? JNI_TRUE : JNI_FALSE;
}

void native_bridge_set_active_window_renderer(JNIEnv* env,
                                              jclass,
                                              jstring renderer,
                                              jlong surface_id,
                                              jlong root_generation) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_active_renderer_changed(to_string(env, renderer),
                                           surface_id > 0 ? static_cast<uint64_t>(surface_id) : 0u,
                                           root_generation > 0 ? static_cast<uint64_t>(root_generation) : 0u);
    }
}

jlong native_bridge_get_gpu_surface_frame_number(JNIEnv*, jclass, jlong surface_id) {
    if (surface_id <= 0) return 0;
    std::shared_ptr<GpuSurfaceFrameCapture> cap;
    {
        std::lock_guard<std::mutex> lock(g_gpu_surfaces_mu);
        auto it = g_gpu_surfaces.find(static_cast<uint64_t>(surface_id));
        if (it == g_gpu_surfaces.end()) return 0;
        cap = it->second;
    }
    std::lock_guard<std::mutex> lock(cap->mu);
    return static_cast<jlong>(cap->frame_number);
}

jboolean native_bridge_commit_gpu_frame(JNIEnv* env,
                                        jclass,
                                        jlong surface_id,
                                        jlong root_generation,
                                        jlong min_frame_number,
                                        jstring tree_json,
                                        jlong committed_seq) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    if (!b || surface_id <= 0) return JNI_FALSE;

    std::shared_ptr<GpuSurfaceFrameCapture> cap;
    {
        std::lock_guard<std::mutex> lock(g_gpu_surfaces_mu);
        auto it = g_gpu_surfaces.find(static_cast<uint64_t>(surface_id));
        if (it != g_gpu_surfaces.end()) {
            cap = it->second;
        }
    }
    // Always call into ArtRuntimeBackend AFTER releasing g_gpu_surfaces_mu to avoid ABBA lock
    // inversion against status_json() (which holds backend mu_ then reads live_gpu_surface_count()).
    if (!cap) {
        b->on_java_record_gpu_event(5 /* rejected_stale_frame */);
        return JNI_FALSE;
    }

    gfx::SharedFrame frame;
    int32_t w = 0;
    int32_t h = 0;
    uint64_t snapped_frame = 0;
    {
        std::lock_guard<std::mutex> lock(cap->mu);
        const uint64_t min_fn = min_frame_number > 0 ? static_cast<uint64_t>(min_frame_number) : 0u;
        if (!cap->frame || cap->width <= 0 || cap->height <= 0 || cap->frame_number <= min_fn) {
            return JNI_FALSE;
        }
        w = cap->width;
        h = cap->height;
        snapped_frame = cap->frame_number;
        frame = cap->frame;
    }

#if defined(__APPLE__)
    // Benchmark control: include GPU completion in the traversal sample
    // without incurring the readback, repacking, or SDL upload costs.
    static const bool wait_for_metal = [] {
        const char* wait = std::getenv("ARTLET_WAIT_FOR_METAL");
        return wait && std::strcmp(wait, "1") == 0;
    }();
    if (wait_for_metal && frame.metal && !frame.metal->wait_until_ready()) return JNI_FALSE;
#elif defined(__linux__)
    static const bool wait_for_dmabuf = [] {
        const char* wait = std::getenv("ARTLET_WAIT_FOR_DMABUF");
        return wait && std::strcmp(wait, "1") == 0;
    }();
    if (wait_for_dmabuf && frame.dmabuf && !frame.dmabuf->wait_until_ready()) return JNI_FALSE;
#endif
    const std::string tree = to_string(env, tree_json);
    const bool committed = b->on_java_commit_rgba_frame(
        std::move(frame),
        static_cast<uint32_t>(w),
        static_cast<uint32_t>(h),
        static_cast<uint32_t>(w) * 4u,
        tree,
        committed_seq > 0 ? static_cast<uint64_t>(committed_seq) : 0u,
        root_generation > 0 ? static_cast<uint64_t>(root_generation) : 0u,
        static_cast<uint64_t>(surface_id),
        snapped_frame);
    return committed ? JNI_TRUE : JNI_FALSE;
}

void native_bridge_record_gpu_event(JNIEnv*, jclass, jint event_kind) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_record_gpu_event(static_cast<int32_t>(event_kind));
    }
}

jlong native_bridge_get_last_frame_fingerprint(JNIEnv*, jclass) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        return static_cast<jlong>(b->last_frame_fingerprint());
    }
    return 0;
}

jbyteArray native_bridge_read_last_gpu_surface_rgba(JNIEnv* env, jclass, jlong surface_id) {
    std::shared_ptr<GpuSurfaceFrameCapture> cap;
    {
        std::lock_guard<std::mutex> lock(g_gpu_surfaces_mu);
        auto it = g_gpu_surfaces.find(static_cast<uint64_t>(surface_id));
        if (it == g_gpu_surfaces.end()) return nullptr;
        cap = it->second;
    }
    gfx::SharedFrame frame;
    size_t size;
    {
        std::lock_guard<std::mutex> lock(cap->mu);
        frame = cap->frame;
        size = static_cast<size_t>(cap->width) * cap->height * 4;
    }
    const auto* pixels = frame.pixels();
    if (!pixels || size > INT32_MAX) return nullptr;
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(size));
    if (!arr) return nullptr;
    env->SetByteArrayRegion(arr, 0, static_cast<jsize>(size), reinterpret_cast<const jbyte*>(pixels));
    return arr;
}

void native_bridge_shutdown_gpu(JNIEnv*, jclass) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->hwui_bridge().shutdown_gl();
    }
}

jboolean native_bridge_is_vsync_diag_enabled(JNIEnv*, jclass) {
    return artlet::gfx::FrameTelemetry::instance().enabled() ? JNI_TRUE : JNI_FALSE;
}

void native_bridge_record_vsync_event(JNIEnv*,
                                      jclass,
                                      jlong generation,
                                      jlong slot,
                                      jlong vsync_id,
                                      jlong request_ns,
                                      jlong scheduled_ns,
                                      jlong wake_ns,
                                      jlong dispatch_ns,
                                      jlong missed_slots,
                                      jint receiver_count,
                                      jint source_kind,
                                      jint flags) {
    auto& tel = artlet::gfx::FrameTelemetry::instance();
    if (!tel.enabled()) return;
    artlet::gfx::VsyncSample s;
    s.generation = generation > 0 ? static_cast<uint64_t>(generation) : 0u;
    s.slot = static_cast<int64_t>(slot);
    s.vsync_id = vsync_id > 0 ? static_cast<uint64_t>(vsync_id) : 0u;
    s.request_ns = static_cast<int64_t>(request_ns);
    s.scheduled_ns = static_cast<int64_t>(scheduled_ns);
    s.wake_ns = static_cast<int64_t>(wake_ns);
    s.dispatch_ns = static_cast<int64_t>(dispatch_ns);
    s.missed_slots = static_cast<int64_t>(missed_slots);
    s.receiver_count = receiver_count > 0 ? static_cast<uint32_t>(receiver_count) : 0u;
    s.source_kind = source_kind > 0 ? static_cast<uint32_t>(source_kind) : 0u;
    s.flags = static_cast<uint32_t>(flags);
    tel.record_vsync(s);
}

void native_bridge_prepare_frame_commit(JNIEnv*,
                                        jclass,
                                        jint cause,
                                        jlong vsync_id,
                                        jlong intended_vsync_ns,
                                        jlong traversal_start_ns,
                                        jlong draw_start_ns,
                                        jlong tree_dump_ns) {
    auto& tel = artlet::gfx::FrameTelemetry::instance();
    if (!tel.enabled()) return;
    artlet::gfx::PendingFrameTiming t;
    t.valid = true;
    t.cause = cause > 0 ? static_cast<uint32_t>(cause) : 0u;
    t.vsync_id = vsync_id > 0 ? static_cast<uint64_t>(vsync_id) : 0u;
    t.intended_vsync_ns = static_cast<int64_t>(intended_vsync_ns);
    t.traversal_start_ns = static_cast<int64_t>(traversal_start_ns);
    t.draw_start_ns = static_cast<int64_t>(draw_start_ns);
    t.tree_dump_ns = static_cast<int64_t>(tree_dump_ns);
    tel.set_pending_frame_timing(t);
}

void pack_vsync_pulse(JNIEnv* env,
                      jlongArray out_arr,
                      const artlet::gfx::VsyncPulse& pulse,
                      int64_t wake_ns,
                      artlet::gfx::VsyncSourceKind source_kind) {
    if (!out_arr || env->GetArrayLength(out_arr) < 11) return;
    jlong buf[11] = {
        static_cast<jlong>(pulse.generation),
        static_cast<jlong>(pulse.slot),
        static_cast<jlong>(pulse.vsync_id),
        static_cast<jlong>(pulse.intended_vsync_ns),
        static_cast<jlong>(pulse.frame_interval_ns),
        static_cast<jlong>(pulse.deadline_ns),
        static_cast<jlong>(pulse.expected_presentation_ns),
        static_cast<jlong>(pulse.request_ns),
        static_cast<jlong>(pulse.missed_slots),
        static_cast<jlong>(wake_ns),
        static_cast<jlong>(static_cast<uint32_t>(source_kind)),
    };
    env->SetLongArrayRegion(out_arr, 0, 11, buf);
}

jlong native_bridge_monotonic_ns(JNIEnv*, jclass) {
    return static_cast<jlong>(artlet::pal::host_monotonic_ns());
}

jint native_bridge_vsync_init(JNIEnv*, jclass, jboolean controlled) {
    return static_cast<jint>(
        artlet::gfx::HostVsyncEngine::instance().init(controlled == JNI_TRUE));
}

void native_bridge_vsync_shutdown(JNIEnv*, jclass) {
    artlet::gfx::HostVsyncEngine::instance().shutdown();
}

void native_bridge_vsync_schedule(JNIEnv*, jclass) {
    artlet::gfx::HostVsyncEngine::instance().schedule_next();
}

void native_bridge_vsync_cancel(JNIEnv*, jclass) {
    artlet::gfx::HostVsyncEngine::instance().cancel_pending();
}

jboolean native_bridge_vsync_consume_due(JNIEnv* env, jclass, jlongArray out_arr) {
    auto& engine = artlet::gfx::HostVsyncEngine::instance();
    artlet::gfx::VsyncPulse pulse{};
    int64_t wake_ns = 0;
    if (!engine.consume_fd_wakeup(&pulse, &wake_ns)) {
        return JNI_FALSE;
    }
    pack_vsync_pulse(env, out_arr, pulse, wake_ns, engine.source_kind());
    return JNI_TRUE;
}

void native_bridge_vsync_consume_pump(JNIEnv* env, jclass, jlongArray out_arr) {
    auto& engine = artlet::gfx::HostVsyncEngine::instance();
    const auto pulse = engine.consume_sync_pump();
    pack_vsync_pulse(env, out_arr, pulse, 0, engine.source_kind());
}

void native_bridge_vsync_query_latest(JNIEnv* env, jclass, jlongArray out_arr) {
    auto& engine = artlet::gfx::HostVsyncEngine::instance();
    const auto pulse = engine.query_latest_data();
    pack_vsync_pulse(env, out_arr, pulse, 0, engine.source_kind());
}

jfloat native_bridge_vsync_get_refresh_hz(JNIEnv*, jclass) {
    return static_cast<jfloat>(artlet::gfx::HostVsyncEngine::instance().effective_refresh_hz());
}

jlong native_bridge_vsync_get_frame_interval_ns(JNIEnv*, jclass) {
    return static_cast<jlong>(artlet::gfx::HostVsyncEngine::instance().frame_interval_ns());
}

void native_bridge_vsync_set_paused(JNIEnv*, jclass, jboolean paused) {
    artlet::gfx::HostVsyncEngine::instance().set_paused(paused == JNI_TRUE);
}

void native_bridge_ack_input_seq(JNIEnv*, jclass, jlong input_seq) {
    if (input_seq <= 0) return;
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_ack_input_seq(static_cast<uint64_t>(input_seq));
    }
}

void native_bridge_ack_input_seqs(JNIEnv* env, jclass, jlongArray seqs_arr) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    if (!b || !seqs_arr) return;
    const jsize n = env->GetArrayLength(seqs_arr);
    if (n <= 0) return;
    std::vector<jlong> raw(static_cast<size_t>(n));
    env->GetLongArrayRegion(seqs_arr, 0, n, raw.data());
    std::vector<uint64_t> seqs;
    seqs.reserve(raw.size());
    for (jlong v : raw) {
        if (v > 0) seqs.push_back(static_cast<uint64_t>(v));
    }
    if (!seqs.empty()) {
        b->on_java_ack_input_seqs(seqs.data(), seqs.size());
    }
}

void native_bridge_set_pending_commit_input_seqs(JNIEnv* env, jclass, jlongArray seqs_arr) {
    auto* b = g_active_backend.load(std::memory_order_acquire);
    if (!b) return;
    if (!seqs_arr) {
        b->on_java_set_pending_commit_input_seqs(nullptr, 0);
        return;
    }
    const jsize n = env->GetArrayLength(seqs_arr);
    if (n <= 0) {
        b->on_java_set_pending_commit_input_seqs(nullptr, 0);
        return;
    }
    std::vector<jlong> raw(static_cast<size_t>(n));
    env->GetLongArrayRegion(seqs_arr, 0, n, raw.data());
    std::vector<uint64_t> seqs;
    seqs.reserve(raw.size());
    for (jlong v : raw) {
        if (v > 0) seqs.push_back(static_cast<uint64_t>(v));
    }
    b->on_java_set_pending_commit_input_seqs(seqs.data(), seqs.size());
}

void native_bridge_set_pointer_icon(JNIEnv*, jclass, jint icon_type) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_set_pointer_icon(static_cast<int32_t>(icon_type));
    }
}

void native_bridge_set_ime_focus_rect(JNIEnv*, jclass, jint left, jint top, jint right, jint bottom) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_set_ime_focus_rect(static_cast<int32_t>(left), static_cast<int32_t>(top),
                                      static_cast<int32_t>(right), static_cast<int32_t>(bottom));
    }
}

jstring native_bridge_get_host_clipboard_text(JNIEnv* env, jclass) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        const std::string txt = b->on_java_get_host_clipboard_text();
        if (!txt.empty()) {
            return env->NewStringUTF(txt.c_str());
        }
    }
    return nullptr;
}

void native_bridge_set_host_clipboard_text(JNIEnv* env, jclass, jstring text) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_set_host_clipboard_text(to_string(env, text));
    }
}

void native_bridge_on_display_changed(JNIEnv*,
                                      jclass,
                                      jint width,
                                      jint height,
                                      jint dpi,
                                      jboolean freeform,
                                      jboolean handles_resize_in_place) {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        b->on_java_display_changed(
            width > 0 ? static_cast<uint32_t>(width) : 0u,
            height > 0 ? static_cast<uint32_t>(height) : 0u,
            dpi > 0 ? static_cast<uint32_t>(dpi) : 0u,
            freeform != JNI_FALSE,
            handles_resize_in_place != JNI_FALSE);
    }
}

jobjectArray native_bridge_show_file_dialog(JNIEnv* env,
                                            jclass,
                                            jstring jmode,
                                            jstring jmime,
                                            jstring jdefault_name) {
    auto to_utf8 = [&](jstring js) -> std::string {
        if (!js) return {};
        const char* chars = env->GetStringUTFChars(js, nullptr);
        if (!chars) return {};
        std::string out(chars);
        env->ReleaseStringUTFChars(js, chars);
        return out;
    };
    const std::string mode = to_utf8(jmode);
    const std::string mime = to_utf8(jmime);
    const std::string def_name = to_utf8(jdefault_name);
    auto queued = vfs::documents::take();
    auto res = queued ? gfx::FileDialogResult{true, std::move(*queued)}
                      : gfx::show_file_dialog(mode, mime, def_name);
    if (!res.handled) {
        return nullptr;
    }
    for (auto& path : res.paths) {
        path = vfs::documents::select(mode, path);
        if (path.empty()) {
            res.paths.clear();
            break;
        }
    }
    jclass str_cls = env->FindClass("java/lang/String");
    if (!str_cls) return nullptr;
    jobjectArray arr = env->NewObjectArray(static_cast<jsize>(res.paths.size()), str_cls, nullptr);
    env->DeleteLocalRef(str_cls);
    if (!arr) return nullptr;
    for (size_t i = 0; i < res.paths.size(); ++i) {
        jstring s = env->NewStringUTF(res.paths[i].c_str());
        env->SetObjectArrayElement(arr, static_cast<jsize>(i), s);
        env->DeleteLocalRef(s);
    }
    return arr;
}

// ---- Sandboxed java.lang.UNIXProcess & android.util.Log hooks (Phase 2) ----

std::atomic<AndroidLogBufWriteFn> g_android_log_buf_write{nullptr};

std::string jbytearray_cstr(JNIEnv* env, jbyteArray arr) {
    if (!arr) return {};
    const jsize len = env->GetArrayLength(arr);
    if (len <= 0) return {};
    std::string buf(static_cast<size_t>(len), '\0');
    env->GetByteArrayRegion(arr, 0, len, reinterpret_cast<jbyte*>(buf.data()));
    size_t nul = buf.find('\0');
    if (nul != std::string::npos) buf.resize(nul);
    return buf;
}

void decode_nul_block(JNIEnv* env, jbyteArray arr, jint count, std::vector<std::string>* out) {
    if (!arr || count <= 0 || !out) return;
    const jsize len = env->GetArrayLength(arr);
    if (len <= 0) return;
    std::string buf(static_cast<size_t>(len), '\0');
    env->GetByteArrayRegion(arr, 0, len, reinterpret_cast<jbyte*>(buf.data()));
    size_t pos = 0;
    for (jint i = 0; i < count && pos < buf.size(); ++i) {
        size_t nul = buf.find('\0', pos);
        if (nul == std::string::npos) nul = buf.size();
        out->emplace_back(buf.substr(pos, nul - pos));
        pos = nul + 1;
    }
}

void throw_java_io_exception(JNIEnv* env, const std::string& msg) {
    jclass ex_cls = env->FindClass("java/io/IOException");
    if (ex_cls) {
        env->ThrowNew(ex_cls, msg.c_str());
        env->DeleteLocalRef(ex_cls);
    }
}

jint unix_process_fork_and_exec(JNIEnv* env,
                                jobject /*process*/,
                                jbyteArray prog,
                                jbyteArray arg_block,
                                jint argc,
                                jbyteArray env_block,
                                jint envc,
                                jbyteArray dir,
                                jintArray std_fds,
                                jboolean redirect_error_stream) {
    if (!prog || !std_fds || env->GetArrayLength(std_fds) < 3) {
        throw_java_io_exception(env, "Invalid arguments to UNIXProcess.forkAndExec");
        return -1;
    }
    std::vector<std::string> argv;
    argv.push_back(jbytearray_cstr(env, prog));
    decode_nul_block(env, arg_block, argc, &argv);

    std::vector<std::string> env_vars;
    decode_nul_block(env, env_block, envc, &env_vars);

    const std::string cwd = jbytearray_cstr(env, dir);

    jint* fds_ptr = env->GetIntArrayElements(std_fds, nullptr);
    if (!fds_ptr) {
        throw_java_io_exception(env, "Failed to access std_fds");
        return -1;
    }
    int fds[3] = {fds_ptr[0], fds_ptr[1], fds_ptr[2]};
    std::string err;
    int pid = shell::VirtualShellHost::instance().spawn_java_process(
        argv, env_vars, cwd, fds, redirect_error_stream == JNI_TRUE, &err);
    if (pid < 0) {
        env->ReleaseIntArrayElements(std_fds, fds_ptr, JNI_ABORT);
        throw_java_io_exception(env, err.empty() ? "Virtual process spawn failed" : err);
        return -1;
    }
    fds_ptr[0] = fds[0];
    fds_ptr[1] = fds[1];
    fds_ptr[2] = fds[2];
    env->ReleaseIntArrayElements(std_fds, fds_ptr, 0);
    return static_cast<jint>(pid);
}

jint unix_process_wait_for_exit(JNIEnv*, jobject, jint pid) {
    return static_cast<jint>(shell::VirtualShellHost::instance().wait_java_process(pid));
}

void unix_process_destroy(JNIEnv*, jobject, jint pid) {
    shell::VirtualShellHost::instance().destroy_java_process(pid);
}

bool register_unix_process_sandbox(JNIEnv* env) {
    jclass cls = env->FindClass("java/lang/UNIXProcess");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return true;  // Non-fatal if class absent on minimal pack.
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("forkAndExec", "([B[BI[BI[B[IZ)I",
                        reinterpret_cast<void*>(&unix_process_fork_and_exec)),
        make_jni_method("waitForProcessExit", "(I)I",
                        reinterpret_cast<void*>(&unix_process_wait_for_exit)),
        make_jni_method("destroyProcess", "(I)V",
                        reinterpret_cast<void*>(&unix_process_destroy)),
    };
    const jint rc = env->RegisterNatives(cls, kMethods,
                                         static_cast<jint>(std::size(kMethods)));
    env->DeleteLocalRef(cls);
    if (rc != JNI_OK && env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return true;
}

char android_priority_char(jint priority) {
    switch (priority) {
        case 2: return 'V';
        case 3: return 'D';
        case 4: return 'I';
        case 5: return 'W';
        case 6: return 'E';
        case 7: return 'A';
        default: return 'I';
    }
}

jint android_log_println_native(JNIEnv* env,
                                jclass /*clazz*/,
                                jint buf_id,
                                jint priority,
                                jstring tag_obj,
                                jstring msg_obj) {
    if (!msg_obj || buf_id < 0 || buf_id >= 8) {
        jclass npe = env->FindClass("java/lang/NullPointerException");
        if (npe) {
            env->ThrowNew(npe, !msg_obj ? "println needs a message" : "bad bufID");
            env->DeleteLocalRef(npe);
        }
        return -1;
    }
    const char* tag = tag_obj ? env->GetStringUTFChars(tag_obj, nullptr) : nullptr;
    const char* msg = env->GetStringUTFChars(msg_obj, nullptr);
    const char* safe_tag = tag ? tag : "";
    const char* safe_msg = msg ? msg : "";

    int written = 0;
    auto orig = g_android_log_buf_write.load(std::memory_order_acquire);
    if (!orig) {
        orig = reinterpret_cast<AndroidLogBufWriteFn>(::dlsym(RTLD_DEFAULT, "__android_log_buf_write"));
        if (orig) g_android_log_buf_write.store(orig, std::memory_order_release);
    }
    if (orig) {
        written = orig(buf_id, priority, safe_tag, safe_msg);
    } else {
        written = static_cast<int>(std::strlen(safe_msg));
    }

    auto& shell_host = shell::VirtualShellHost::instance();
    if (shell_host.log_capture_enabled()) {
        shell::LogRingBuffer::Entry entry;
        entry.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
        auto* b = g_active_backend.load(std::memory_order_acquire);
        entry.uid = b ? b->logical_uid() : 10000u;
        entry.pid = static_cast<int32_t>(::getpid());
        entry.level = android_priority_char(priority);
        entry.tag = safe_tag;
        entry.message = safe_msg;
        shell_host.append_log(std::move(entry));
    }

    if (tag) env->ReleaseStringUTFChars(tag_obj, tag);
    if (msg) env->ReleaseStringUTFChars(msg_obj, msg);
    return static_cast<jint>(written);
}

bool register_android_log_hook(JNIEnv* env) {
    jclass cls = env->FindClass("android/util/Log");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("println_native", "(IILjava/lang/String;Ljava/lang/String;)I",
                        reinterpret_cast<void*>(&android_log_println_native)),
    };
    const jint rc = env->RegisterNatives(cls, kMethods, 1);
    env->DeleteLocalRef(cls);
    if (rc != JNI_OK && env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return true;
}

// ---- android.net.LocalSocketImpl host JNI (sandbox-scoped abstract/filesystem Unix sockets) ----

jfieldID g_fd_descriptor_field = nullptr;

int extract_java_fd(JNIEnv* env, jobject fd_obj) {
    if (!fd_obj || !g_fd_descriptor_field) return -1;
    return env->GetIntField(fd_obj, g_fd_descriptor_field);
}

void throw_local_socket_io(JNIEnv* env, const char* op, int err_code) {
    jclass cls = env->FindClass("java/io/IOException");
    if (!cls) return;
    char msg[256];
    std::snprintf(msg, sizeof(msg), "%s: %s", op, std::strerror(err_code));
    env->ThrowNew(cls, msg);
    env->DeleteLocalRef(cls);
}

uint64_t fnv1a_local_socket_hash(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

bool make_local_socket_addr(const std::string& name,
                            int ns,
                            bool is_bind,
                            sockaddr_un* out_addr,
                            socklen_t* out_len,
                            int* out_err) {
    if (name.empty()) {
        *out_err = EINVAL;
        return false;
    }
    std::memset(out_addr, 0, sizeof(*out_addr));
    out_addr->sun_family = AF_UNIX;

    // Namespace: 0=ABSTRACT, 1=RESERVED (/dev/socket), 2=FILESYSTEM.
    if (ns == 1) {
        *out_err = EACCES;
        return false;
    }
    if (ns == 0) {
        const uint64_t hash = fnv1a_local_socket_hash(name);
#if defined(__linux__)
        char abstract_name[64];
        const int n = std::snprintf(abstract_name, sizeof(abstract_name), "artlet-%ld-%016llx",
                                    static_cast<long>(::getpid()),
                                    static_cast<unsigned long long>(hash));
        if (n <= 0 || static_cast<size_t>(n + 1) >= sizeof(out_addr->sun_path)) {
            *out_err = ENAMETOOLONG;
            return false;
        }
        out_addr->sun_path[0] = '\0';
        std::memcpy(out_addr->sun_path + 1, abstract_name, static_cast<size_t>(n));
        *out_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n);
        return true;
#else
        std::string sock_path;
        std::string container = vfs::paths::container_root();
        char suffix[48];
        std::snprintf(suffix, sizeof(suffix), ".ls-%016llx",
                      static_cast<unsigned long long>(hash));
        if (!container.empty()) {
            sock_path = container + "/tmp/" + suffix;
        }
        if (sock_path.empty() || sock_path.size() >= sizeof(out_addr->sun_path)) {
            char tmp_path[96];
            std::snprintf(tmp_path, sizeof(tmp_path), "/tmp/artlet-ls-%ld-%016llx",
                          static_cast<long>(::getpid()),
                          static_cast<unsigned long long>(hash));
            sock_path = tmp_path;
        }
        if (sock_path.size() >= sizeof(out_addr->sun_path)) {
            *out_err = ENAMETOOLONG;
            return false;
        }
        if (is_bind) {
            struct stat st{};
            if (::lstat(sock_path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
                ::unlink(sock_path.c_str());
            }
        }
        std::memcpy(out_addr->sun_path, sock_path.c_str(), sock_path.size() + 1);
        *out_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sock_path.size() + 1);
        return true;
#endif
    }
    if (ns == 2) {
        const auto intent = is_bind ? vfs::paths::Intent::Mutate : vfs::paths::Intent::Write;
        const std::string resolved = vfs::paths::resolve(AT_FDCWD, name.c_str(), intent);
        if (resolved.empty()) {
            *out_err = errno ? errno : EACCES;
            return false;
        }
        if (resolved.size() >= sizeof(out_addr->sun_path)) {
            *out_err = ENAMETOOLONG;
            return false;
        }
        std::memcpy(out_addr->sun_path, resolved.c_str(), resolved.size() + 1);
        *out_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + resolved.size() + 1);
        return true;
    }
    *out_err = EINVAL;
    return false;
}

void local_socket_bind_local(JNIEnv* env, jobject, jobject fd_obj, jstring name_js, jint ns) {
    const int fd = extract_java_fd(env, fd_obj);
    if (fd < 0) {
        throw_local_socket_io(env, "bindLocal", EBADF);
        return;
    }
    sockaddr_un addr{};
    socklen_t addr_len = 0;
    int err = 0;
    if (!make_local_socket_addr(to_string(env, name_js), ns, /*is_bind=*/true,
                                &addr, &addr_len, &err)) {
        throw_local_socket_io(env, "bindLocal", err);
        return;
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0) {
        throw_local_socket_io(env, "bindLocal", errno);
    }
}

void local_socket_connect_local(JNIEnv* env, jobject, jobject fd_obj, jstring name_js, jint ns) {
    const int fd = extract_java_fd(env, fd_obj);
    if (fd < 0) {
        throw_local_socket_io(env, "connectLocal", EBADF);
        return;
    }
    sockaddr_un addr{};
    socklen_t addr_len = 0;
    int err = 0;
    if (!make_local_socket_addr(to_string(env, name_js), ns, /*is_bind=*/false,
                                &addr, &addr_len, &err)) {
        throw_local_socket_io(env, "connectLocal", err);
        return;
    }
    int rc = 0;
    do {
        rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), addr_len);
    } while (rc < 0 && errno == EINTR);
    if (rc != 0) {
        throw_local_socket_io(env, "connectLocal", errno);
    }
}

jint local_socket_read_native(JNIEnv* env, jobject, jobject fd_obj) {
    const int fd = extract_java_fd(env, fd_obj);
    if (fd < 0) {
        throw_local_socket_io(env, "read", EBADF);
        return -1;
    }
    uint8_t byte = 0;
    ssize_t n = 0;
    do {
        n = ::read(fd, &byte, 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        throw_local_socket_io(env, "read", errno);
        return -1;
    }
    return n == 0 ? -1 : static_cast<jint>(byte);
}

jint local_socket_readba_native(JNIEnv* env, jobject, jbyteArray buf, jint off, jint len,
                                jobject fd_obj) {
    const int fd = extract_java_fd(env, fd_obj);
    if (fd < 0) {
        throw_local_socket_io(env, "read", EBADF);
        return -1;
    }
    if (!buf) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "buffer is null");
        return -1;
    }
    const jsize arr_len = env->GetArrayLength(buf);
    if (off < 0 || len < 0 || off > arr_len - len) {
        env->ThrowNew(env->FindClass("java/lang/ArrayIndexOutOfBoundsException"), "invalid range");
        return -1;
    }
    if (len == 0) return 0;
    std::vector<uint8_t> tmp(static_cast<size_t>(len));
    ssize_t n = 0;
    do {
        n = ::read(fd, tmp.data(), tmp.size());
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        throw_local_socket_io(env, "read", errno);
        return -1;
    }
    if (n == 0) return -1;
    env->SetByteArrayRegion(buf, off, static_cast<jsize>(n),
                            reinterpret_cast<const jbyte*>(tmp.data()));
    return static_cast<jint>(n);
}

void local_socket_write_native(JNIEnv* env, jobject, jint b, jobject fd_obj) {
    const int fd = extract_java_fd(env, fd_obj);
    if (fd < 0) {
        throw_local_socket_io(env, "write", EBADF);
        return;
    }
    const uint8_t byte = static_cast<uint8_t>(b & 0xFF);
    ssize_t n = 0;
    do {
        n = ::write(fd, &byte, 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        throw_local_socket_io(env, "write", errno);
    }
}

void local_socket_writeba_native(JNIEnv* env, jobject, jbyteArray buf, jint off, jint len,
                                 jobject fd_obj) {
    const int fd = extract_java_fd(env, fd_obj);
    if (fd < 0) {
        throw_local_socket_io(env, "write", EBADF);
        return;
    }
    if (!buf) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "buffer is null");
        return;
    }
    const jsize arr_len = env->GetArrayLength(buf);
    if (off < 0 || len < 0 || off > arr_len - len) {
        env->ThrowNew(env->FindClass("java/lang/ArrayIndexOutOfBoundsException"), "invalid range");
        return;
    }
    if (len == 0) return;
    std::vector<uint8_t> tmp(static_cast<size_t>(len));
    env->GetByteArrayRegion(buf, off, len, reinterpret_cast<jbyte*>(tmp.data()));
    if (env->ExceptionCheck()) return;
    size_t written = 0;
    while (written < tmp.size()) {
        ssize_t n = ::write(fd, tmp.data() + written, tmp.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw_local_socket_io(env, "write", errno);
            return;
        }
        if (n == 0) {
            throw_local_socket_io(env, "write", EPIPE);
            return;
        }
        written += static_cast<size_t>(n);
    }
}

jobject local_socket_get_peer_creds(JNIEnv* env, jobject, jobject fd_obj) {
    const int fd = extract_java_fd(env, fd_obj);
    if (fd < 0) {
        throw_local_socket_io(env, "getPeerCredentials", EBADF);
        return nullptr;
    }
    jclass creds_cls = env->FindClass("android/net/Credentials");
    if (!creds_cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        throw_local_socket_io(env, "getPeerCredentials", ENOSYS);
        return nullptr;
    }
    jmethodID ctor = env->GetMethodID(creds_cls, "<init>", "(III)V");
    if (!ctor) {
        env->DeleteLocalRef(creds_cls);
        if (env->ExceptionCheck()) env->ExceptionClear();
        throw_local_socket_io(env, "getPeerCredentials", ENOSYS);
        return nullptr;
    }
    jint uid = 10000;
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        uid = static_cast<jint>(b->logical_uid());
    }
    jobject res = env->NewObject(creds_cls, ctor, static_cast<jint>(::getpid()), uid, uid);
    env->DeleteLocalRef(creds_cls);
    return res;
}

bool register_local_socket_natives(JNIEnv* env) {
    jclass fd_cls = env->FindClass("java/io/FileDescriptor");
    if (fd_cls) {
        g_fd_descriptor_field = env->GetFieldID(fd_cls, "descriptor", "I");
        env->DeleteLocalRef(fd_cls);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (!g_fd_descriptor_field) return true;

    jclass cls = env->FindClass("android/net/LocalSocketImpl");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("bindLocal", "(Ljava/io/FileDescriptor;Ljava/lang/String;I)V",
                        reinterpret_cast<void*>(&local_socket_bind_local)),
        make_jni_method("connectLocal", "(Ljava/io/FileDescriptor;Ljava/lang/String;I)V",
                        reinterpret_cast<void*>(&local_socket_connect_local)),
        make_jni_method("read_native", "(Ljava/io/FileDescriptor;)I",
                        reinterpret_cast<void*>(&local_socket_read_native)),
        make_jni_method("readba_native", "([BIILjava/io/FileDescriptor;)I",
                        reinterpret_cast<void*>(&local_socket_readba_native)),
        make_jni_method("write_native", "(ILjava/io/FileDescriptor;)V",
                        reinterpret_cast<void*>(&local_socket_write_native)),
        make_jni_method("writeba_native", "([BIILjava/io/FileDescriptor;)V",
                        reinterpret_cast<void*>(&local_socket_writeba_native)),
        make_jni_method("getPeerCredentials_native",
                        "(Ljava/io/FileDescriptor;)Landroid/net/Credentials;",
                        reinterpret_cast<void*>(&local_socket_get_peer_creds)),
    };
    const jint rc = env->RegisterNatives(cls, kMethods, static_cast<jint>(std::size(kMethods)));
    env->DeleteLocalRef(cls);
    if (rc != JNI_OK && env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return true;
}

// Align android.os.Binder calling identity with Artlet's logical Android UID
// (matching Process.myUid()) instead of AOSP IPCThreadState's raw host getuid().
// All five methods are @CriticalNative on Android 17 (no JNIEnv*/jclass params).
struct BinderCallingIdentity {
    bool explicit_identity = false;
    jint uid = -1;
    jint pid = -1;
};

thread_local BinderCallingIdentity tl_binder_identity;

jint current_logical_uid() {
    if (auto* b = g_active_backend.load(std::memory_order_acquire)) {
        return static_cast<jint>(b->logical_uid());
    }
    return 10000;
}

jint binder_get_calling_uid() {
    return tl_binder_identity.uid >= 0 ? tl_binder_identity.uid : current_logical_uid();
}

jint binder_get_calling_pid() {
    return tl_binder_identity.pid >= 0 ? tl_binder_identity.pid : static_cast<jint>(::getpid());
}

jboolean binder_has_explicit_identity() {
    return tl_binder_identity.explicit_identity ? JNI_TRUE : JNI_FALSE;
}

jlong binder_clear_calling_identity() {
    const uint32_t uid = static_cast<uint32_t>(binder_get_calling_uid());
    const uint32_t pid = static_cast<uint32_t>(binder_get_calling_pid()) & 0x7fffffffu;
    const uint32_t explicit_bit = tl_binder_identity.explicit_identity ? 0x80000000u : 0u;
    const uint64_t token = (static_cast<uint64_t>(uid) << 32) | pid | explicit_bit;
    tl_binder_identity.uid = current_logical_uid();
    tl_binder_identity.pid = static_cast<jint>(::getpid());
    tl_binder_identity.explicit_identity = true;
    return static_cast<jlong>(token);
}

void binder_restore_calling_identity(jlong token) {
    const uint64_t raw = static_cast<uint64_t>(token);
    tl_binder_identity.uid = static_cast<jint>(raw >> 32);
    tl_binder_identity.pid = static_cast<jint>(raw & 0x7fffffffu);
    tl_binder_identity.explicit_identity = (raw & 0x80000000u) != 0;
}

bool register_binder_identity_natives(JNIEnv* env) {
    jclass cls = env->FindClass("android/os/Binder");
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return true;
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("getCallingUid", "()I", reinterpret_cast<void*>(&binder_get_calling_uid)),
        make_jni_method("getCallingPid", "()I", reinterpret_cast<void*>(&binder_get_calling_pid)),
        make_jni_method("hasExplicitIdentity", "()Z",
                        reinterpret_cast<void*>(&binder_has_explicit_identity)),
        make_jni_method("clearCallingIdentity", "()J",
                        reinterpret_cast<void*>(&binder_clear_calling_identity)),
        make_jni_method("restoreCallingIdentity", "(J)V",
                        reinterpret_cast<void*>(&binder_restore_calling_identity)),
    };
    const jint rc = env->RegisterNatives(cls, kMethods, static_cast<jint>(std::size(kMethods)));
    env->DeleteLocalRef(cls);
    if (rc != JNI_OK && env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return true;
}

// ---- Private Camera2 JNI bindings (registered on HostCameraService & HostCameraDevice) ----

void set_string_out_arg(JNIEnv* env, jobjectArray out_err, const std::string& msg) {
    if (!env || !out_err || env->GetArrayLength(out_err) < 1) return;
    jstring jmsg = env->NewStringUTF(msg.c_str());
    if (jmsg) {
        env->SetObjectArrayElement(out_err, 0, jmsg);
        env->DeleteLocalRef(jmsg);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
}

jlong cam_svc_stage_reload(JNIEnv* env, jclass, jobjectArray out_err) {
    std::string err;
    const uint64_t gen = camera::CameraSourceRegistry::instance().stage_reload(&err);
    if (gen == 0) {
        set_string_out_arg(env, out_err, err.empty() ? "invalid camera configuration" : err);
        return 0;
    }
    return static_cast<jlong>(gen);
}

jbyteArray cam_svc_read_staged_image_bytes(JNIEnv* env, jclass, jlong gen, jint camera_id) {
    if (gen <= 0) return nullptr;
    auto bytes = camera::CameraSourceRegistry::instance().read_staged_image_bytes(
        static_cast<uint64_t>(gen), camera_id);
    if (bytes.empty()) return nullptr;
    jbyteArray out = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (!out) return nullptr;
    env->SetByteArrayRegion(out, 0, static_cast<jsize>(bytes.size()),
                            reinterpret_cast<const jbyte*>(bytes.data()));
    return out;
}

jboolean cam_svc_set_staged_decoded_frame(JNIEnv* env,
                                          jclass,
                                          jlong gen,
                                          jint camera_id,
                                          jbyteArray rgba_arr,
                                          jint width,
                                          jint height) {
    if (gen <= 0 || !rgba_arr || width <= 0 || height <= 0) return JNI_FALSE;
    const jsize len = env->GetArrayLength(rgba_arr);
    if (len <= 0) return JNI_FALSE;
    std::vector<uint8_t> rgba(static_cast<size_t>(len));
    env->GetByteArrayRegion(rgba_arr, 0, len, reinterpret_cast<jbyte*>(rgba.data()));
    if (env->ExceptionCheck()) return JNI_FALSE;
    return camera::CameraSourceRegistry::instance().set_staged_decoded_rgba(
               static_cast<uint64_t>(gen), camera_id, std::move(rgba), width, height)
               ? JNI_TRUE
               : JNI_FALSE;
}

jboolean cam_svc_commit_staged_reload(JNIEnv* env, jclass, jlong gen, jobjectArray out_err) {
    if (gen <= 0) {
        set_string_out_arg(env, out_err, "invalid camera reload generation");
        return JNI_FALSE;
    }
    std::string err;
    if (camera::CameraSourceRegistry::instance().commit_staged_reload(
            static_cast<uint64_t>(gen), &err)) {
        return JNI_TRUE;
    }
    set_string_out_arg(env, out_err, err.empty() ? "camera commit failed" : err);
    return JNI_FALSE;
}

void cam_svc_abort_staged_reload(JNIEnv*, jclass, jlong gen) {
    if (gen > 0) {
        camera::CameraSourceRegistry::instance().abort_staged_reload(static_cast<uint64_t>(gen));
    }
}

void cam_svc_set_session_open(JNIEnv*, jclass, jint camera_id, jboolean open) {
    camera::CameraSourceRegistry::instance().set_session_open(camera_id, open == JNI_TRUE);
}

jlong cam_dev_resolve_surface(JNIEnv* env, jclass, jobject surface, jintArray out_info5) {
    int32_t info[5]{};
    const uint64_t sid = camera::resolve_camera_surface_info(env, surface, info);
    if (sid != 0 && out_info5 && env->GetArrayLength(out_info5) >= 5) {
        jint jinfo[5] = {info[0], info[1], info[2], info[3], info[4]};
        env->SetIntArrayRegion(out_info5, 0, 5, jinfo);
    }
    return static_cast<jlong>(sid);
}

jint cam_dev_deliver_frame(JNIEnv* env,
                           jclass,
                           jint camera_id,
                           jobject surface,
                           jint target_w,
                           jint target_h,
                           jint crop_l,
                           jint crop_t,
                           jint crop_r,
                           jint crop_b,
                           jint sensor_w,
                           jint sensor_h,
                           jlong timestamp_ns) {
    return static_cast<jint>(camera::deliver_camera_frame_to_surface(
        env, surface, camera_id, target_w, target_h,
        crop_l, crop_t, crop_r, crop_b, sensor_w, sensor_h,
        static_cast<int64_t>(timestamp_ns)));
}

jbyteArray cam_dev_copy_cropped_rgba(JNIEnv* env,
                                     jclass,
                                     jint camera_id,
                                     jint dst_w,
                                     jint dst_h,
                                     jint crop_l,
                                     jint crop_t,
                                     jint crop_r,
                                     jint crop_b,
                                     jint sensor_w,
                                     jint sensor_h) {
    std::vector<uint8_t> rgba;
    if (!camera::copy_camera_cropped_rgba(camera_id, dst_w, dst_h,
                                          crop_l, crop_t, crop_r, crop_b,
                                          sensor_w, sensor_h, &rgba) ||
        rgba.empty()) {
        return nullptr;
    }
    jbyteArray out = env->NewByteArray(static_cast<jsize>(rgba.size()));
    if (!out) return nullptr;
    env->SetByteArrayRegion(out, 0, static_cast<jsize>(rgba.size()),
                            reinterpret_cast<const jbyte*>(rgba.data()));
    return out;
}

jboolean cam_dev_deliver_jpeg(JNIEnv* env,
                              jclass,
                              jobject surface,
                              jbyteArray jpeg_arr,
                              jint width,
                              jint height,
                              jlong timestamp_ns) {
    if (!surface || !jpeg_arr || width <= 0 || height <= 0) return JNI_FALSE;
    const jsize len = env->GetArrayLength(jpeg_arr);
    if (len <= 0) return JNI_FALSE;
    std::vector<uint8_t> bytes(static_cast<size_t>(len));
    env->GetByteArrayRegion(jpeg_arr, 0, len, reinterpret_cast<jbyte*>(bytes.data()));
    if (env->ExceptionCheck()) return JNI_FALSE;
    return camera::deliver_camera_jpeg_to_surface(
               env, surface, bytes.data(), bytes.size(),
               width, height, static_cast<int64_t>(timestamp_ns))
               ? JNI_TRUE
               : JNI_FALSE;
}

void register_camera_host_service_natives(JNIEnv* env) {
    if (jclass cls = env->FindClass("dev/artlet/services/HostCameraService")) {
        const JNINativeMethod kSvcMethods[] = {
            make_jni_method("nativeStageCameraReload", "([Ljava/lang/String;)J",
                            reinterpret_cast<void*>(&cam_svc_stage_reload)),
            make_jni_method("nativeReadStagedCameraImageBytes", "(JI)[B",
                            reinterpret_cast<void*>(&cam_svc_read_staged_image_bytes)),
            make_jni_method("nativeSetStagedCameraDecodedFrame", "(JI[BII)Z",
                            reinterpret_cast<void*>(&cam_svc_set_staged_decoded_frame)),
            make_jni_method("nativeCommitStagedCameraReload", "(J[Ljava/lang/String;)Z",
                            reinterpret_cast<void*>(&cam_svc_commit_staged_reload)),
            make_jni_method("nativeAbortStagedCameraReload", "(J)V",
                            reinterpret_cast<void*>(&cam_svc_abort_staged_reload)),
            make_jni_method("nativeSetCameraSessionOpen", "(IZ)V",
                            reinterpret_cast<void*>(&cam_svc_set_session_open)),
        };
        if (env->RegisterNatives(cls, kSvcMethods, static_cast<jint>(std::size(kSvcMethods))) !=
                JNI_OK &&
            env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        env->DeleteLocalRef(cls);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }

    if (jclass cls = env->FindClass("dev/artlet/services/camera/HostCameraDevice")) {
        const JNINativeMethod kDevMethods[] = {
            make_jni_method("nativeResolveCameraSurface", "(Landroid/view/Surface;[I)J",
                            reinterpret_cast<void*>(&cam_dev_resolve_surface)),
            make_jni_method("nativeDeliverCameraFrame", "(ILandroid/view/Surface;IIIIIIIIJ)I",
                            reinterpret_cast<void*>(&cam_dev_deliver_frame)),
            make_jni_method("nativeCopyCameraCroppedRgba", "(IIIIIIIII)[B",
                            reinterpret_cast<void*>(&cam_dev_copy_cropped_rgba)),
            make_jni_method("nativeDeliverCameraJpeg", "(Landroid/view/Surface;[BIIJ)Z",
                            reinterpret_cast<void*>(&cam_dev_deliver_jpeg)),
        };
        if (env->RegisterNatives(cls, kDevMethods, static_cast<jint>(std::size(kDevMethods))) !=
                JNI_OK &&
            env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        env->DeleteLocalRef(cls);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

}  // namespace

void set_android_log_buf_write_fn(AndroidLogBufWriteFn fn) {
    g_android_log_buf_write.store(fn, std::memory_order_release);
}

bool register_audio_natives(JNIEnv* env, std::string* error);

bool register_host_natives(JNIEnv* env,
                           const HwuiBridge* hwui_bridge,
                           bool register_hro_fallback,
                           std::string* error) {
    bool ok = register_android_os_trace_stubs(env, error) &&
              register_display_event_receiver_stubs(env, error) &&
              register_incremental_manager(env, error) &&
              register_performance_hint_manager(env, error) &&
              register_activity_host_stubs(env, error) &&
              register_process_host_stubs(env, error) &&
              capabilities::register_media(env, error) &&
              capabilities::register_display(env, error) &&
              register_surface_and_texture_natives(env, hwui_bridge, error) &&
              register_audio_natives(env, error) &&
              register_opengl_natives(env, error) &&
              register_unix_process_sandbox(env) &&
              register_local_socket_natives(env) &&
              register_binder_identity_natives(env) &&
              register_android_log_hook(env);
#if defined(__APPLE__)
    if (ok) ok = register_file_observer_natives(env, error);
#endif
    if (ok && register_hro_fallback) {
        ok = register_hardware_renderer_observer_stubs(env, error);
    }
    return ok;
}

uint64_t live_gpu_surface_count() {
    std::lock_guard<std::mutex> lock(g_gpu_surfaces_mu);
    return static_cast<uint64_t>(g_gpu_surfaces.size());
}

std::string to_string(JNIEnv* env, jstring js) {
    if (!js) return {};
    const char* utf = env->GetStringUTFChars(js, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(js, utf);
    return out;
}

bool register_native_bridge(JNIEnv* env, ArtRuntimeBackend* backend, std::string* error) {
    jclass cls = env->FindClass("dev/artlet/bootstrap/NativeBridge");
    if (!cls) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "dev.artlet.bootstrap.NativeBridge not found on bootclasspath";
        return false;
    }
    const JNINativeMethod kMethods[] = {
        make_jni_method("nativeOnReady", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                        reinterpret_cast<void*>(&native_bridge_on_ready)),
        make_jni_method("nativeOnError", "(Ljava/lang/String;)V",
                        reinterpret_cast<void*>(&native_bridge_on_error)),
        make_jni_method("nativeOnRuntimeError", "(Ljava/lang/String;Ljava/lang/String;)V",
                        reinterpret_cast<void*>(&native_bridge_on_runtime_error)),
        make_jni_method("nativeOnActivityChanged", "(Ljava/lang/String;Ljava/lang/String;)V",
                        reinterpret_cast<void*>(&native_bridge_on_activity_changed)),
        make_jni_method("nativeCommitBitmap", "(Landroid/graphics/Bitmap;IIILjava/lang/String;J)I",
                        reinterpret_cast<void*>(&native_bridge_commit_bitmap)),
        make_jni_method("nativeCommitFrame", "([IIILjava/lang/String;J)Z",
                        reinterpret_cast<void*>(&native_bridge_commit_frame)),
        make_jni_method("nativeOnAppTeardownComplete", "(Ljava/lang/String;)V",
                        reinterpret_cast<void*>(&native_bridge_on_app_teardown_complete)),
        make_jni_method("nativeWakeInotifyFd", "(ILjava/lang/String;)Z",
                        reinterpret_cast<void*>(&native_bridge_wake_inotify_fd)),
        make_jni_method("nativeCloseFd", "(I)V",
                        reinterpret_cast<void*>(&native_bridge_close_fd)),
        make_jni_method("nativeSetRequiredGlEsVersion", "(I)V",
                        reinterpret_cast<void*>(&set_required_gles)),
        make_jni_method("nativeVulkanFeatures", "()[I", reinterpret_cast<void*>(&vulkan_features)),
        make_jni_method("nativeSetApplicationTargetSdk", "(I)V",
                        reinterpret_cast<void*>(&set_application_target_sdk)),
        make_jni_method("nativeIsGpuRendererSelected", "()Z",
                        reinterpret_cast<void*>(&native_bridge_is_gpu_renderer_selected)),
        make_jni_method("nativeWebViewDrawAvailable", "()Z",
                        reinterpret_cast<void*>(&native_bridge_webview_draw_available)),
        make_jni_method("nativeSetActiveWindowRenderer", "(Ljava/lang/String;JJ)V",
                        reinterpret_cast<void*>(&native_bridge_set_active_window_renderer)),
        make_jni_method("nativeCreateGpuSurface", "(II[J)Landroid/view/Surface;",
                        reinterpret_cast<void*>(&native_bridge_create_gpu_surface)),
        make_jni_method("nativeResizeGpuSurface", "(JII)Z",
                        reinterpret_cast<void*>(&native_bridge_resize_gpu_surface)),
        make_jni_method("nativeDestroyGpuSurface", "(J)V",
                        reinterpret_cast<void*>(&native_bridge_destroy_gpu_surface)),
        make_jni_method("nativeGetGpuSurfaceFrameNumber", "(J)J",
                        reinterpret_cast<void*>(&native_bridge_get_gpu_surface_frame_number)),
        make_jni_method("nativeCommitGpuFrame", "(JJJLjava/lang/String;J)Z",
                        reinterpret_cast<void*>(&native_bridge_commit_gpu_frame)),
        make_jni_method("nativeRecordGpuEvent", "(I)V",
                        reinterpret_cast<void*>(&native_bridge_record_gpu_event)),
        make_jni_method("nativeGetLastFrameFingerprint", "()J",
                        reinterpret_cast<void*>(&native_bridge_get_last_frame_fingerprint)),
        make_jni_method("nativeReadLastGpuSurfaceRgba", "(J)[B",
                        reinterpret_cast<void*>(&native_bridge_read_last_gpu_surface_rgba)),
        make_jni_method("nativeShutdownGpu", "()V",
                        reinterpret_cast<void*>(&native_bridge_shutdown_gpu)),
        make_jni_method("nativeSnapshotCompositedLayers",
                        "(J)[Ldev/artlet/window/HostChildLayer;",
                        reinterpret_cast<void*>(&native_bridge_snapshot_composited_layers)),
        make_jni_method("nativeReadChildSurfaceArgb", "(JJ[I[I)[I",
                        reinterpret_cast<void*>(&native_bridge_read_child_surface_argb)),
        make_jni_method("nativeIsVsyncDiagEnabled", "()Z",
                        reinterpret_cast<void*>(&native_bridge_is_vsync_diag_enabled)),
        make_jni_method("nativeRecordVsyncEvent", "(JJJJJJJJIII)V",
                        reinterpret_cast<void*>(&native_bridge_record_vsync_event)),
        make_jni_method("nativePrepareFrameCommit", "(IJJJJJ)V",
                        reinterpret_cast<void*>(&native_bridge_prepare_frame_commit)),
        make_jni_method("nativeMonotonicNs", "()J",
                        reinterpret_cast<void*>(&native_bridge_monotonic_ns)),
        make_jni_method("nativeVsyncInit", "(Z)I",
                        reinterpret_cast<void*>(&native_bridge_vsync_init)),
        make_jni_method("nativeVsyncShutdown", "()V",
                        reinterpret_cast<void*>(&native_bridge_vsync_shutdown)),
        make_jni_method("nativeVsyncSchedule", "()V",
                        reinterpret_cast<void*>(&native_bridge_vsync_schedule)),
        make_jni_method("nativeVsyncCancel", "()V",
                        reinterpret_cast<void*>(&native_bridge_vsync_cancel)),
        make_jni_method("nativeVsyncConsumeDue", "([J)Z",
                        reinterpret_cast<void*>(&native_bridge_vsync_consume_due)),
        make_jni_method("nativeVsyncConsumePump", "([J)V",
                        reinterpret_cast<void*>(&native_bridge_vsync_consume_pump)),
        make_jni_method("nativeVsyncQueryLatest", "([J)V",
                        reinterpret_cast<void*>(&native_bridge_vsync_query_latest)),
        make_jni_method("nativeVsyncGetRefreshHz", "()F",
                        reinterpret_cast<void*>(&native_bridge_vsync_get_refresh_hz)),
        make_jni_method("nativeVsyncGetFrameIntervalNs", "()J",
                        reinterpret_cast<void*>(&native_bridge_vsync_get_frame_interval_ns)),
        make_jni_method("nativeVsyncSetPaused", "(Z)V",
                        reinterpret_cast<void*>(&native_bridge_vsync_set_paused)),
        make_jni_method("nativeAckInputSeq", "(J)V",
                        reinterpret_cast<void*>(&native_bridge_ack_input_seq)),
        make_jni_method("nativeAckInputSeqs", "([J)V",
                        reinterpret_cast<void*>(&native_bridge_ack_input_seqs)),
        make_jni_method("nativeSetPendingCommitInputSeqs", "([J)V",
                        reinterpret_cast<void*>(&native_bridge_set_pending_commit_input_seqs)),
        make_jni_method("nativeSetPointerIcon", "(I)V",
                        reinterpret_cast<void*>(&native_bridge_set_pointer_icon)),
        make_jni_method("nativeSetImeFocusRect", "(IIII)V",
                        reinterpret_cast<void*>(&native_bridge_set_ime_focus_rect)),
        make_jni_method("nativeGetHostClipboardText", "()Ljava/lang/String;",
                        reinterpret_cast<void*>(&native_bridge_get_host_clipboard_text)),
        make_jni_method("nativeSetHostClipboardText", "(Ljava/lang/String;)V",
                        reinterpret_cast<void*>(&native_bridge_set_host_clipboard_text)),
        make_jni_method("nativeOnDisplayChanged", "(IIIZZ)V",
                        reinterpret_cast<void*>(&native_bridge_on_display_changed)),
        make_jni_method("nativeShowFileDialog",
                        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)[Ljava/lang/String;",
                        reinterpret_cast<void*>(&native_bridge_show_file_dialog)),
    };
    if (env->RegisterNatives(cls, kMethods,
                             static_cast<jint>(sizeof(kMethods) / sizeof(kMethods[0]))) != JNI_OK) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "failed to register NativeBridge JNI methods";
        return false;
    }

    // Register optional desktop hooks individually so older framework JARs within the
    // same 0.1.* series remain compatible when staged via ARTLET_FRAMEWORK_JAR or Runtime Pack.
    const JNINativeMethod kOptionalMethods[] = {
        make_jni_method("nativeVulkanWakeFd", "(Z)I", reinterpret_cast<void*>(&native_vulkan_wake_fd)),
        make_jni_method("nativeConsumeVulkanFrame", "()J", reinterpret_cast<void*>(&native_consume_vulkan_frame)),
        make_jni_method("nativeWantsAppIcon", "()Z",
                        reinterpret_cast<void*>(&native_bridge_wants_app_icon)),
        make_jni_method("nativeSetAppIcon", "(II[B)V",
                        reinterpret_cast<void*>(&native_bridge_set_app_icon)),
    };
    for (const auto& method : kOptionalMethods) {
        if (env->GetStaticMethodID(cls, method.name, method.signature) != nullptr) {
            if (env->RegisterNatives(cls, &method, 1) != JNI_OK && env->ExceptionCheck()) {
                env->ExceptionClear();
            }
        } else if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }

    register_camera_host_service_natives(env);

#if defined(__APPLE__)
    if (!install_darwin_os(env)) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = "failed to install DarwinOs";
        return false;
    }
#endif

    // Bind HostViewRoot child-surface invalidation callback & HostChildLayer constructor.
    {
        JavaVM* vm = nullptr;
        env->GetJavaVM(&vm);
        jclass vr_local = env->FindClass("dev/artlet/window/HostViewRoot");
        jclass cl_local = env->FindClass("dev/artlet/window/HostChildLayer");
        if (env->ExceptionCheck()) env->ExceptionClear();
        std::lock_guard<std::mutex> lock(g_child_scene_mu);
        g_child_scene.vm = vm;
        if (vr_local) {
            g_child_scene.view_root_cls = static_cast<jclass>(env->NewGlobalRef(vr_local));
            g_child_scene.on_child_updated_mid =
                env->GetStaticMethodID(vr_local, "onNativeChildSurfaceUpdated", "(JJ)V");
            env->DeleteLocalRef(vr_local);
        }
        if (cl_local) {
            g_child_scene.child_layer_cls = static_cast<jclass>(env->NewGlobalRef(cl_local));
            g_child_scene.child_layer_ctor =
                env->GetMethodID(cl_local, "<init>", "(JJFFFFZIIIIFFIZZIIIZ)V");
            env->DeleteLocalRef(cl_local);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    artlet::gfx::HostSurfaceRegistry::instance().set_scene_invalidation_hook(
        &on_native_child_scene_invalidated, nullptr, &on_vulkan_frame);

    g_active_backend.store(backend, std::memory_order_release);
    return true;
}

void unbind_backend(ArtRuntimeBackend* backend) {
    g_active_backend.compare_exchange_strong(backend, nullptr);
}

jint destroy_vm(JavaVM* vm) {
#if defined(__APPLE__)
    // DEX entry points and failed launches may never reach HostShutdown.
    wake_file_observer(-1);
#endif
    media::shutdown_image_reader_jni(vm);
    camera::shutdown_camera_metadata_jni();
    camera::CameraSourceRegistry::instance().reset();
    shutdown_opengl_natives(vm);
    shutdown_surface_and_texture_natives(vm);
    {
        std::lock_guard<std::mutex> lock(g_child_scene_mu);
        if (g_child_scene.vm == vm) {
            JNIEnv* env = nullptr;
            if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
                if (g_child_scene.view_root_cls) env->DeleteGlobalRef(g_child_scene.view_root_cls);
                if (g_child_scene.child_layer_cls) env->DeleteGlobalRef(g_child_scene.child_layer_cls);
            }
            if (g_child_scene.wake_fd >= 0) ::close(g_child_scene.wake_fd);
            g_child_scene = {};
        }
    }
    {
        std::lock_guard lock(g_vsync_mu);
        if (g_vsync.vm == vm) {
            JNIEnv* env = nullptr;
            if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
                env->DeleteGlobalRef(g_vsync.cls);
            }
            g_vsync = {};
        }
    }
    // Release the main peer before ART attaches its own shutdown peer.
    const jint detach = vm->DetachCurrentThread();
    const jint destroy = vm->DestroyJavaVM();
    return destroy == JNI_OK ? detach : destroy;
}

}  // namespace art

ArtRuntimeBackend::BootstrapCall::BootstrapCall(ArtRuntimeBackend& backend, std::string* error,
                                                Phase phase)
    : lock_(backend.jni_mu_) {
    {
        std::lock_guard lock(backend.mu_);
        const bool starting = phase == Phase::AllowStartup && !backend.startup_done_;
        if ((!backend.running_ && !starting) ||
            !backend.java_vm_ || !backend.bootstrap_cls_ref_) {
            if (error) *error = "live APK runtime is not running";
            return;
        }
    }
    auto* vm = static_cast<JavaVM*>(backend.java_vm_);
    cls = static_cast<jclass>(backend.bootstrap_cls_ref_);
    jint rc = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (rc == JNI_EDETACHED) {
        rc = vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr);
        if (rc == JNI_OK) attached_vm_ = vm;
    }
    if (rc != JNI_OK || !env) {
        if (error) *error = "failed to attach calling thread to ART VM";
        env = nullptr;
        status = ARTLET_ERR_EXECUTION;
        return;
    }
    status = ARTLET_OK;
}

ArtRuntimeBackend::BootstrapCall::~BootstrapCall() {
    if (attached_vm_) attached_vm_->DetachCurrentThread();
}

jmethodID ArtRuntimeBackend::BootstrapCall::method(const char* name, const char* signature,
                                                   std::string* error) {
    auto mid = env->GetStaticMethodID(cls, name, signature);
    if (!mid || env->ExceptionCheck()) {
        env->ExceptionClear();
        if (error) *error = std::string("ArtletBootstrap.") + name + " not found";
        return nullptr;
    }
    return mid;
}

bool ArtRuntimeBackend::BootstrapCall::exception(const char* message, std::string* error) {
    if (!env->ExceptionCheck()) return false;
    env->ExceptionDescribe();
    env->ExceptionClear();
    if (error) *error = message;
    return true;
}

}  // namespace artlet::runtime
