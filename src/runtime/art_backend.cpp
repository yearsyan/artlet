#include "platform/startup_trace.hpp"
#include "runtime/art_jni.hpp"
#include "platform/virtual_files.hpp"
#include "shell/shell_host.hpp"
#include "audio/pcm.hpp"

#include "graphics/frame_telemetry.hpp"
#include "graphics/host_egl.hpp"
#include "graphics/host_surface_registry.hpp"
#include "graphics/host_surface_texture.hpp"
#include "graphics/host_vsync.hpp"
#include "graphics/vulkan_capabilities.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <system_error>

namespace artlet::runtime {

namespace {

// Keep both older Runtime Packs and independently staged framework JARs usable.
// Only the initial APK loader can request a batch. Dynamic loaders stay on libcore.
void bind_dex_loader(JNIEnv* env, jclass bootstrap, void* create) {
    const char* parallel = std::getenv("ARTLET_PARALLEL_DEX");
    if (!create || (parallel && std::strcmp(parallel, "0") == 0)) return;
    jfieldID enabled = env->GetStaticFieldID(bootstrap, "sParallelDex", "Z");
    if (!enabled) {
        env->ExceptionClear();  // Older framework JAR.
        return;
    }
    char name[] = "nativeCreateCachedClassLoader";
    char signature[] = "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;I)"
                       "Ldalvik/system/PathClassLoader;";
    JNINativeMethod method{name, signature, create};
    if (env->RegisterNatives(bootstrap, &method, 1) == JNI_OK) {
        env->SetStaticBooleanField(bootstrap, enabled, JNI_TRUE);
    } else {
        env->ExceptionClear();
        std::fprintf(stderr, "[Artlet] Cannot bind parallel DEX loader, using serial loading\n");
    }
}

bool ends_with_icase(const std::string& s, const char* suffix) {
    size_t slen = std::strlen(suffix);
    if (s.size() < slen) return false;
    size_t off = s.size() - slen;
    for (size_t i = 0; i < slen; ++i) {
        char a = s[off + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

std::filesystem::path find_artlet_framework_dex(const RuntimePackManifest& manifest) {
    if (const char* env_dex = std::getenv("ARTLET_FRAMEWORK_JAR")) {
        std::filesystem::path p(env_dex);
        if (std::filesystem::exists(p)) return p;
    }
    if (const char* env_dex = std::getenv("ARTLET_FRAMEWORK_DEX")) {
        std::filesystem::path p(env_dex);
        if (std::filesystem::exists(p)) return p;
    }

    if (auto dir = pal::executable_dir(); !dir.empty()) {
        for (const char* name : {"artlet-framework.jar", "artlet-framework.dex"}) {
            std::filesystem::path beside = dir / name;
            if (std::filesystem::exists(beside)) return beside;
        }
    }

    for (const char* name : {"artlet-framework.jar", "artlet-framework.dex"}) {
        std::filesystem::path in_pack = manifest.root_dir / "bootclasspath" / name;
        if (std::filesystem::exists(in_pack)) return in_pack;
    }
    return {};
}

}  // namespace

ArtRuntimeBackend::~ArtRuntimeBackend() {
    stop();
}

artlet_status_t ArtRuntimeBackend::start(const artlet_runtime_config_t& config, std::string* error) {
    return start_with_task(config, error, {});
}

artlet_status_t ArtRuntimeBackend::start_with_task(const artlet_runtime_config_t& config,
                                                   std::string* error,
                                                   const std::function<void()>& task) {
    const std::string target = config.target_path ? config.target_path : "";
    if (!ends_with_icase(target, ".apk")) {
        if (error) *error = "target must be an .apk file";
        return ARTLET_ERR_INVALID_ARG;
    }
    if (!config.data_dir || !*config.data_dir) {
        if (error) *error = "APK mode requires an application data directory";
        return ARTLET_ERR_INVALID_ARG;
    }
    if (!config.runtime_pack_dir || config.runtime_pack_dir[0] == '\0') {
        if (error) {
            *error = "runtime pack directory not set (pass --runtime-pack or set ARTLET_RUNTIME_PACK)";
        }
        return ARTLET_ERR_INVALID_ARG;
    }

    if (!load_runtime_pack_manifest(config.runtime_pack_dir, &manifest_, error)) {
        return ARTLET_ERR_NOT_FOUND;
    }

#if defined(__APPLE__)
    const auto& caps = manifest_.capabilities;
    if (std::find(caps.begin(), caps.end(), "headless-apk") == caps.end() ||
        manifest_.core_native_classes.empty()) {
        if (error) *error = "macOS APK mode requires a headless-apk Runtime Pack";
        return ARTLET_ERR_UNSUPPORTED;
    }
    if ((!config.headless || (config.entry_class && *config.entry_class)) &&
        std::find(caps.begin(), caps.end(), "offscreen-activity") == caps.end()) {
        if (error) *error = "Application-only pack requires --headless without --entry";
        return ARTLET_ERR_UNSUPPORTED;
    }
#endif
    std::filesystem::path framework_dex = find_artlet_framework_dex(manifest_);
    if (framework_dex.empty()) {
        if (error) {
            *error = "artlet-framework.dex not found (rebuild Artlet with Android SDK or set ARTLET_FRAMEWORK_DEX)";
        }
        return ARTLET_ERR_NOT_FOUND;
    }

    uint32_t w = config.display_width > 0 ? config.display_width : kDefaultDisplayWidth;
    uint32_t h = config.display_height > 0 ? config.display_height : kDefaultDisplayHeight;
    if (!fb_.allocate(w, h, error)) {
        return ARTLET_ERR_RUNTIME_INIT;
    }
    fb_.clear({14, 18, 26, 255});

    {
        std::lock_guard<std::mutex> lock(mu_);
        startup_done_ = false;
        art_library_loaded_ = false;
        window_preparing_ = static_cast<bool>(task);
        startup_ok_ = false;
        app_teardown_done_ = false;
        cli_stopping_ = false;
        gl_shutdown_done_ = false;
        vm_thread_exited_ = false;
        startup_error_.clear();
        logical_uid_ = config.logical_uid >= 10000u ? config.logical_uid : 10000u;
        if (config.headless != 0) {
            wants_app_icon_.store(false, std::memory_order_release);
        }
        window_icon_width_ = 0;
        window_icon_height_ = 0;
        window_icon_rgba_.clear();
        display_width_ = w;
        display_height_ = h;
        display_dpi_ = config.display_dpi > 0 ? config.display_dpi : kDefaultDisplayDpi;
        handles_resize_in_place_ = false;
        handles_resize_in_place_atomic_.store(false, std::memory_order_release);
        data_dir_ = std::filesystem::absolute(config.data_dir).lexically_normal().string();
        target_path_ = std::filesystem::absolute(target).lexically_normal().string();
        entry_class_ = config.entry_class ? config.entry_class : "";
        inspected_ = {};
        inspection_valid_ = false;
        inspect_pixels_ = false;
        inspection_count_ = 0;
        inspection_error_.clear();
        activity_stack_.clear();
        frame_id_ = 0;
        tree_version_ = 0;
        input_seq_ = 0;
        committed_input_seq_ = 0;
        completed_input_seqs_.clear();
        pending_commit_seqs_.clear();
        last_frame_fingerprint_ = 0;
        uncaught_error_count_ = 0;
        active_window_renderer_ = "none";
        active_surface_id_ = 0;
        active_root_generation_ = 0;
        published_pixels_ = {};
        shared_metal_frames_ = shared_event_frames_ = 0;
        metal_presents_ = 0;
        present_path_ = PresentPath::Inactive;
        shared_dmabuf_frames_ = shared_egl_frames_ = 0;
        dmabuf_presents_ = egl_image_presents_ = 0;
#if defined(__linux__)
        gfx::WindowImage::downloads = 0;
#endif
        published_gpu_frames_ = 0;
        sync_dropped_frames_ = 0;
        redraw_requests_ = 0;
        rejected_stale_frames_ = 0;
        commit_failures_ = 0;
        recovered_surface_losses_ = 0;
        network_online_ = true;
        network_latency_ms_ = 0;
        last_error_.clear();
        clock_.reset(config.clock_mode);
        last_idle_reason_ = "idle";
    }
    {
        auto& tel = gfx::FrameTelemetry::instance();
        tel.reset();
        tel.set_display_config(
            config.clock_mode == ARTLET_CLOCK_CONTROLLED ? gfx::VsyncSourceTag::Controlled
                                                         : gfx::VsyncSourceTag::Software,
            60.0,
            16'666'667LL,
            0);
    }

    // Finish process-wide setenv calls before SDL starts reading the environment.
    configure_vm_environment();
    // JNI_CreateJavaVM attaches the calling thread as Android's main thread.
    // -Xss cannot enlarge that existing stack. Darwin's default worker stack
    // (512 KiB) is too small for nested Compose measure/layout on host ART.
    struct Launch {
        ArtRuntimeBackend* backend;
        std::filesystem::path dex;
        bool controlled;
    };
    auto entry = [](void* arg) -> void* {
        std::unique_ptr<Launch> launch(static_cast<Launch*>(arg));
        launch->backend->run_apk_on_vm_thread(launch->dex, launch->controlled);
        return nullptr;
    };
    pthread_attr_t attr;
    pthread_t thread;
    int rc = pthread_attr_init(&attr);
    if (!rc) {
        size_t size = 0;
        rc = pthread_attr_getstacksize(&attr, &size);
        constexpr size_t min_stack = 8 * 1024 * 1024;
        if (!rc && size < min_stack) rc = pthread_attr_setstacksize(&attr, min_stack);
        if (!rc) {
            auto* launch = new Launch{this, framework_dex, config.clock_mode == ARTLET_CLOCK_CONTROLLED};
            rc = pthread_create(&thread, &attr, entry, launch);
            if (rc) delete launch;
        }
        pthread_attr_destroy(&attr);
    }
    if (rc) {
        if (error) *error = std::string("Cannot create ART main thread: ") + std::strerror(rc);
        std::lock_guard lock(mu_);
        running_ = false;
        return ARTLET_ERR_RUNTIME_INIT;
    }
    vm_thread_ = thread;

    // Caller stops the backend even after a startup error, under the CLI deadline.
    // Interpreter-only ART must inflate and lay out the first frame before
    // reporting readiness. Large APKs can exceed 15s on a busy host.
    const auto& args = manifest_.extra_vm_args;
    const auto timeout = std::chrono::seconds(
        std::find(args.begin(), args.end(), "-Xint") != args.end() ? 45 : 15);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    if (task) {
#if defined(__linux__)
        // EGL can pull in Mesa's LLVM before ART has relocated its own
        // __jit_debug_descriptor. Order the two loads, then overlap SDL
        // preparation with VM boot and application startup as before.
        std::unique_lock ready(mu_);
        cv_.wait_until(ready, deadline, [this] { return art_library_loaded_ || startup_done_; });
        const bool prepare = art_library_loaded_;
        ready.unlock();
        if (prepare) task();
        ready.lock();
        window_preparing_ = false;
        ready.unlock();
        cv_.notify_all();
#else
        task();
#endif
    }
    std::unique_lock<std::mutex> lock(mu_);
    if (!cv_.wait_until(lock, deadline, [this] { return startup_done_; })) {
        lock.unlock();
        {
            BootstrapCall call(*this, nullptr, BootstrapCall::Phase::AllowStartup);
            if (call.env) {
                std::string ignore;
                if (auto dump_fn = call.method("dumpStartupTimeout", "()V", &ignore)) {
                    call.env->CallStaticVoidMethod(call.cls, dump_fn);
                    call.exception("exception in ArtletBootstrap.dumpStartupTimeout", &ignore);
                }
            }
        }
        if (error) {
            *error = "timed out waiting for Android application startup (" +
                     std::to_string(timeout.count()) + "s)";
        }
        return ARTLET_ERR_TIMEOUT;
    }
    if (!startup_ok_) {
        if (error) *error = startup_error_.empty() ? "Android application startup failed" : startup_error_;
        return ARTLET_ERR_RUNTIME_INIT;
    }
#if defined(__APPLE__)
    if (!config.headless && activity_name_.empty()) {
        if (error) *error = "APK has no Activity and requires --headless";
        return ARTLET_ERR_UNSUPPORTED;
    }
#endif
    return ARTLET_OK;
}

void ArtRuntimeBackend::run_apk_on_vm_thread(const std::filesystem::path& framework_dex,
                                             bool controlled) {
    artlet::startup::mark("vm_thread");
    // Declared before VmOwner so DestroyJavaVM() completes before signaling worker exit,
    // and every early startup failure path also signals vm_thread_exited_ immediately.
    struct VmThreadExitGuard {
        ArtRuntimeBackend& self;
        ~VmThreadExitGuard() {
            {
                std::lock_guard lock(self.mu_);
                self.running_ = false;
                self.vm_thread_exited_ = true;
            }
            self.cv_.notify_all();
        }
    } exit_guard{*this};

    void* vm_ptr = nullptr;
    void* env_ptr = nullptr;
    std::string error;
    if (!init_vm_and_host_runtime(framework_dex, &vm_ptr, &env_ptr, &error)) {
        on_java_error(error);
        return;
    }

    art::VmOwner vm(static_cast<JavaVM*>(vm_ptr));
    auto* env = static_cast<JNIEnv*>(env_ptr);
    if (!art::register_native_bridge(env, this, &error)) {
        on_java_error(error);
        return;
    }

    if (libsoundpool_.is_open()) {
        auto configure = reinterpret_cast<void (*)(audio::Factory)>(
                libsoundpool_.symbol("artlet_soundpool_configure", nullptr));
        if (configure) configure(audio::factory);
    }
    if (libartlet_nb_.is_open()) {
        if (compat_mode_ != "off") {
            auto capture = reinterpret_cast<bool (*)(JNIEnv*)>(
                    libartlet_nb_.symbol("artlet_nb_register_compat", nullptr));
            if (capture && !capture(env)) {
                if (env->ExceptionCheck()) env->ExceptionClear();
                std::fprintf(stderr, "[Artlet][compat] Native diagnostics unavailable\n");
            }
        }
        auto set_audio = reinterpret_cast<void (*)(audio::Factory, audio::InputFactory)>(
                libartlet_nb_.symbol("artlet_nb_set_audio_factories", nullptr));
        if (set_audio) {
            set_audio(audio::factory, audio::input_factory);
        }
        auto init_routing = reinterpret_cast<void (*)(JNIEnv*)>(
                libartlet_nb_.symbol("artlet_nb_register_audio_routing", nullptr));
        if (init_routing) init_routing(env);
        auto install = reinterpret_cast<bool (*)(JNIEnv*, audio::Factory)>(
                libartlet_nb_.symbol("artlet_nb_register_activity", nullptr));
        if (install && !install(env, audio::factory)) {
            if (env->ExceptionCheck()) env->ExceptionDescribe();
            on_java_error("Failed to register NativeActivity bridge");
            return;
        }
    }

    jclass boot_cls = env->FindClass("dev/artlet/bootstrap/ArtletBootstrap");
    jmethodID run = boot_cls ? env->GetStaticMethodID(
        boot_cls, "runApk", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;IIIIZ)V") : nullptr;
    if (!run || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        on_java_error(boot_cls ? "ArtletBootstrap.runApk method not found"
                               : "dev.artlet.bootstrap.ArtletBootstrap not found");
        return;
    }

    bind_dex_loader(env, boot_cls, libart_.symbol("ArtletCreateCachedClassLoader", nullptr));
    auto boot_global = static_cast<jclass>(env->NewGlobalRef(boot_cls));
    if (!boot_global) {
        env->ExceptionClear();
        on_java_error("failed to retain ArtletBootstrap");
        return;
    }
    {
        std::unique_lock lock(jni_mu_);
        java_vm_ = vm.get();
        bootstrap_cls_ref_ = boot_global;
    }

    jstring apk = env->NewStringUTF(target_path_.c_str());
    jstring entry = env->NewStringUTF(entry_class_.c_str());
    jstring data = env->NewStringUTF(data_dir_.c_str());
    // Blocks in the main Looper until requestStop() completes Activity teardown.
    if (!env->ExceptionCheck()) {
        artlet::startup::mark("bootstrap_begin");
        env->CallStaticVoidMethod(boot_cls, run, apk, entry, data,
                                  static_cast<jint>(fb_.width()), static_cast<jint>(fb_.height()),
                                  static_cast<jint>(display_dpi_), static_cast<jint>(logical_uid_),
                                  controlled ? JNI_TRUE : JNI_FALSE);
    }
    env->DeleteLocalRef(apk);
    env->DeleteLocalRef(entry);
    env->DeleteLocalRef(data);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        on_java_error("uncaught exception in ArtletBootstrap.runApk()");
    }

    // Wake wait_idle before waiting for outstanding JNI callers to detach.
    {
        std::lock_guard lock(mu_);
        running_ = false;
    }
    cv_.notify_all();
    {
        std::unique_lock lock(jni_mu_);
        bootstrap_cls_ref_ = nullptr;
        java_vm_ = nullptr;
        env->DeleteGlobalRef(boot_global);
    }
    const uint64_t leaked_surfaces = art::live_gpu_surface_count();
    if (leaked_surfaces > 0) {
        on_java_runtime_error(
            "shutdown",
            "Leaked " + std::to_string(leaked_surfaces) + " live GPU surface(s) after Activity teardown");
    }
    // Pools can outlive their Activity. Stop callbacks before destroying ART and SDL.
    if (libartlet_nb_.is_open()) {
        auto shutdown = reinterpret_cast<void (*)()>(
                libartlet_nb_.symbol("artlet_nb_shutdown_presenters", nullptr));
        if (shutdown) shutdown();
    }
    if (libsoundpool_.is_open()) {
        auto shutdown = reinterpret_cast<void (*)(JNIEnv*)>(
                libsoundpool_.symbol("artlet_soundpool_shutdown", nullptr));
        if (shutdown) shutdown(env);
    }
    // Release Ganesh/EGL resources on RenderThread before tearing down the ART VM.
    gfx::FrameTelemetry::instance().shutdown();
    hwui_bridge_.shutdown_gl();
    {
        std::lock_guard lock(mu_);
        gl_shutdown_done_ = true;
    }
    cv_.notify_all();
    // DestroyJavaVM waits for non-daemon Java workers. NativeBridge remains
    // bound so exceptions during the last writes still reach the exit code.
    // exit_guard notifies vm_thread_exited_ on scope exit after destroy_vm().
    jint destroy_rc = JNI_OK;
    if (JavaVM* raw_vm = vm.release()) {
        destroy_rc = art::destroy_vm(raw_vm);
        vfs::shutdown();
        if (destroy_rc != JNI_OK) {
            on_java_runtime_error("shutdown",
                                  "DestroyJavaVM failed with code " + std::to_string(destroy_rc));
        }
    }
    if (const char* diag = std::getenv("ARTLET_SHUTDOWN_DIAG"); diag && std::strcmp(diag, "1") == 0) {
        std::fprintf(stderr, "[Artlet][Shutdown] liveGpuSurfaces=%llu destroyVmRc=%d\n",
                     static_cast<unsigned long long>(leaked_surfaces),
                     static_cast<int>(destroy_rc));
        std::fflush(stderr);
    }
}

void ArtRuntimeBackend::join_vm_thread() {
    int rc = pthread_join(*vm_thread_, nullptr);
    if (rc) throw std::system_error(rc, std::generic_category(), "Joining ART main thread");
    vm_thread_.reset();
}

void ArtRuntimeBackend::stop() {
    if (vm_thread_.has_value()) {
        {
            BootstrapCall call(*this, nullptr);
            if (call.env) {
                std::string error;
                if (auto stop = call.method("requestStop", "()V", &error)) {
                    call.env->CallStaticVoidMethod(call.cls, stop);
                    call.exception("exception in ArtletBootstrap.requestStop", &error);
                }
                if (!error.empty()) on_java_runtime_error("stop", error);
            }
        }
        // Never detach. The worker owns the VM and may still call this backend.
        join_vm_thread();
        art::unbind_backend(this);
    }
    std::lock_guard lock(mu_);
    hwui_bridge_.reset();
    libjavacrypto_.close();
    libandroid_runtime_.close();
    libhwui_artlet_.close();
    libart_.close();
    libstats_jni_.close();
    librs_jni_.close();
    libaudioeffect_jni_.close();
    libmedia_jni_.close();
    libsoundpool_.close();
    running_ = false;
}

bool ArtRuntimeBackend::stop_for_cli(std::chrono::milliseconds vm_destroy_grace,
                                     std::chrono::milliseconds total_deadline,
                                     bool* out_app_teardown_done,
                                     std::string* out_diag) {
    if (out_app_teardown_done) *out_app_teardown_done = false;
    if (!vm_thread_.has_value()) {
        stop();
        if (out_app_teardown_done) *out_app_teardown_done = true;
        return true;
    }
    const auto t_start = std::chrono::steady_clock::now();
    const auto hard_deadline = t_start + total_deadline;
    cli_stopping_ = true;
    {
        BootstrapCall call(*this, nullptr);
        if (call.env) {
            std::string error;
            if (auto stop_fn = call.method("requestStop", "()V", &error)) {
                call.env->CallStaticVoidMethod(call.cls, stop_fn);
                call.exception("exception in ArtletBootstrap.requestStop", &error);
            }
            if (!error.empty()) on_java_runtime_error("stop", error);
        }
    }

    // Phase 1: wait for clean Java Activity/Service/Looper teardown AND RenderThread GL shutdown.
    bool teardown_ok = false;
    bool app_done = false;
    bool gl_done = false;
    bool vm_done = false;
    std::string residual;
    {
        std::unique_lock lock(mu_);
        cv_.wait_until(lock, hard_deadline, [&] {
            return (app_teardown_done_ && gl_shutdown_done_) || vm_thread_exited_;
        });
        app_done = app_teardown_done_;
        gl_done = gl_shutdown_done_;
        vm_done = vm_thread_exited_;
        teardown_ok = (app_done && gl_done) || vm_done;
        residual = remaining_non_daemon_threads_;
    }
    const auto t_teardown = std::chrono::steady_clock::now();
    const auto teardown_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_teardown - t_start).count();
    if (out_app_teardown_done) *out_app_teardown_done = teardown_ok;
    if (!teardown_ok) {
        if (out_diag) {
            if (app_done && !gl_done) {
                *out_diag = "GPU RenderThread GL shutdown timed out after " +
                            std::to_string(teardown_ms) + "ms";
            } else {
                *out_diag = "Java app lifecycle teardown timed out after " +
                            std::to_string(teardown_ms) + "ms";
            }
        }
        return false;
    }

    // Phase 2: give DestroyJavaVM() a bounded grace window to exit cleanly.
    if (!vm_done) {
        const auto grace_deadline = std::min(hard_deadline, t_teardown + vm_destroy_grace);
        std::unique_lock lock(mu_);
        cv_.wait_until(lock, grace_deadline, [&] { return vm_thread_exited_; });
        vm_done = vm_thread_exited_;
        residual = remaining_non_daemon_threads_;
    }
    if (vm_done) {
        join_vm_thread();
        art::unbind_backend(this);
        std::lock_guard lock(mu_);
        hwui_bridge_.reset();
        libjavacrypto_.close();
        libandroid_runtime_.close();
        libhwui_artlet_.close();
        libart_.close();
        libstats_jni_.close();
        librs_jni_.close();
        libaudioeffect_jni_.close();
        libmedia_jni_.close();
        libsoundpool_.close();
        running_ = false;
        return true;
    }
    const auto total_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t_start).count();
    if (out_diag) {
        *out_diag = "teardown=" + std::to_string(teardown_ms) + "ms, vm_grace=" +
                    std::to_string(total_ms - teardown_ms) + "ms, non_daemon_threads=[" +
                    residual + "]";
    }
    return false;
}

void ArtRuntimeBackend::on_java_ready(const std::string& package_name,
                                      const std::string& activity_name,
                                      const std::string& app_label) {
    shell::VirtualShellHost::instance().update_package_name(package_name);
    {
        std::lock_guard<std::mutex> lock(mu_);
        package_name_ = package_name;
        app_label_ = app_label;
        artlet::startup::mark("java_ready");
        artlet::startup::snapshot("java_ready");
        activity_name_ = activity_name;
        running_ = true;
        startup_done_ = true;
        startup_ok_ = true;
    }
    cv_.notify_all();
}

std::string ArtRuntimeBackend::window_title() const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!app_label_.empty()) return app_label_;
    if (!package_name_.empty()) return package_name_;
    return {};
}

bool ArtRuntimeBackend::copy_window_icon(uint32_t* out_width,
                                         uint32_t* out_height,
                                         std::vector<uint8_t>* out_rgba) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (window_icon_width_ == 0 || window_icon_height_ == 0 || window_icon_rgba_.empty()) {
        return false;
    }
    if (out_width) *out_width = window_icon_width_;
    if (out_height) *out_height = window_icon_height_;
    if (out_rgba) *out_rgba = window_icon_rgba_;
    return true;
}

void ArtRuntimeBackend::set_wants_app_icon(bool enabled) {
    wants_app_icon_.store(enabled, std::memory_order_release);
    if (!enabled) {
        std::lock_guard<std::mutex> lock(mu_);
        window_icon_width_ = 0;
        window_icon_height_ = 0;
        window_icon_rgba_.clear();
    }
}

void ArtRuntimeBackend::on_java_set_app_icon(uint32_t width,
                                             uint32_t height,
                                             std::vector<uint8_t> rgba) {
    if (!wants_app_icon()) return;
    if (width == 0 || height == 0 || width > 1024u || height > 1024u) return;
    if (rgba.size() != static_cast<size_t>(width) * static_cast<size_t>(height) * 4u) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        window_icon_width_ = width;
        window_icon_height_ = height;
        window_icon_rgba_ = std::move(rgba);
    }
    // Hold listener_mu_ across notification (matching notify_frame_committed) so
    // set_app_icon_listener(nullptr) during SDL teardown waits for any in-flight call.
    std::lock_guard<std::mutex> lock(listener_mu_);
    if (app_icon_listener_) {
        app_icon_listener_();
    }
}

void ArtRuntimeBackend::on_java_error(const std::string& message) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!startup_done_) {
            startup_error_ = message;
            startup_ok_ = false;
            startup_done_ = true;
        }
        ++uncaught_error_count_;
        last_error_ = message;
        running_ = false;
    }
    cv_.notify_all();
}

void ArtRuntimeBackend::on_java_runtime_error(const std::string& source, const std::string& detail) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        ++uncaught_error_count_;
        last_error_ = source.empty() ? detail : ("[" + source + "] " + detail);
    }
    cv_.notify_all();
}

bool ArtRuntimeBackend::has_uncaught_error() const {
    std::lock_guard<std::mutex> lock(mu_);
    return uncaught_error_count_ > 0;
}

void ArtRuntimeBackend::on_java_activity_changed(const std::string& top_activity_name,
                                                 const std::string& backstack_json) {
    std::vector<std::string> parsed_stack;
    json::Value v;
    if (json::parse(backstack_json, v) && v.is_array()) {
        for (const auto& item : v.as_array()) {
            parsed_stack.push_back(item.as_string());
        }
    }
    std::lock_guard<std::mutex> lock(mu_);
    activity_name_ = top_activity_name;
    activity_stack_ = std::move(parsed_stack);
}

void ArtRuntimeBackend::on_java_teardown_complete(const std::string& remaining_non_daemon_threads) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        app_teardown_done_ = true;
        remaining_non_daemon_threads_ = remaining_non_daemon_threads;
    }
    cv_.notify_all();
}

json::Value ArtRuntimeBackend::status_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    json::Value::Object obj;
    obj["backend"] = name();
    obj["mode"] = "apk";
    obj["running"] = is_running();
    obj["logicalUid"] = logical_uid_;
    obj["aospTag"] = manifest_.aosp_tag;
    obj["androidApiLevel"] = manifest_.android_api_level;
    obj["targetPath"] = target_path_;
    obj["packageName"] = package_name_;
    obj["appLabel"] = app_label_;
    obj["activityName"] = activity_name_;
    {
        json::Value::Array stack_arr;
        for (const auto& s : activity_stack_) {
            stack_arr.emplace_back(s);
        }
        obj["activityStack"] = json::Value(std::move(stack_arr));
    }
    obj["entryClass"] = entry_class_;
    obj["frameId"] = frame_id_;
    obj["treeVersion"] = tree_version_;
    obj["inputSequence"] = committed_input_seq_;
    const bool has_tree = inspection_valid_ && inspected_.meta.frame_id == frame_id_;
    obj["treeCaptured"] = has_tree;
    obj["treeCaptureCount"] = inspection_count_;
    obj["nodeCount"] = static_cast<uint64_t>(has_tree ? inspected_.nodes.size() : 0);
    obj["clockMode"] = (clock_.mode() == ARTLET_CLOCK_CONTROLLED) ? "controlled" : "realtime";
    obj["uptimeMs"] = clock_.uptime_ms();
    obj["uncaughtErrorCount"] = uncaught_error_count_;
    obj["lastError"] = last_error_;
    {
        json::Value::Object disp;
        disp["width"] = static_cast<uint64_t>(display_width_);
        disp["height"] = static_cast<uint64_t>(display_height_);
        disp["dpi"] = static_cast<uint64_t>(display_dpi_);
        disp["windowMode"] = freeform_mode_ ? "freeform" : "fixed";
        disp["handlesResizeInPlace"] = handles_resize_in_place_;
        obj["display"] = json::Value(std::move(disp));
    }
    {
        json::Value::Object net;
        net["online"] = network_online_;
        net["latencyMs"] = static_cast<int64_t>(network_latency_ms_);
        net["transport"] = network_online_ ? "wifi" : "none";
        obj["network"] = json::Value(std::move(net));
    }
    {
        HwuiStats hw{};
        hwui_bridge_.get_stats(&hw);
        json::Value::Object gfx;
        gfx["requested"] = graphics_telemetry_.requested;
        gfx["selected"] = graphics_telemetry_.selected;
        gfx["pipeline"] = graphics_telemetry_.pipeline;
        gfx["accelerated"] = graphics_telemetry_.accelerated;
        gfx["glesMajor"] = static_cast<int64_t>(graphics_telemetry_.gles_major);
        gfx["glesMinor"] = static_cast<int64_t>(graphics_telemetry_.gles_minor);
        gfx["maxTextureSize"] = static_cast<int64_t>(
            hw.max_texture_size > 0 ? hw.max_texture_size : graphics_telemetry_.max_texture_size);
        gfx["eglPlatform"] = graphics_telemetry_.egl_platform;
        gfx["eglVendor"] = hw.egl_vendor[0] ? std::string(hw.egl_vendor) : graphics_telemetry_.egl_vendor;
        gfx["glVendor"] = hw.gl_vendor[0] ? std::string(hw.gl_vendor) : graphics_telemetry_.gl_vendor;
        gfx["glRenderer"] = hw.gl_renderer[0] ? std::string(hw.gl_renderer) : graphics_telemetry_.gl_renderer;
        gfx["glVersion"] = hw.gl_version[0] ? std::string(hw.gl_version) : graphics_telemetry_.gl_version;
        gfx["submittedFrames"] = hw.submitted_frames;
        gfx["completedFrames"] = hw.completed_frames;
        gfx["droppedFrames"] = hw.dropped_frames;
        gfx["gpuLayersCreated"] = hw.gpu_layers_created;
        gfx["contextLosses"] = hw.context_losses;
        gfx["readbackMsP50"] = hw.readback_ms_p50;
        gfx["activeWindowRenderer"] = active_window_renderer_;
        gfx["activeSurfaceId"] = active_surface_id_;
        gfx["activeRootGeneration"] = active_root_generation_;
        gfx["liveGpuSurfaces"] = art::live_gpu_surface_count();
        gfx["publishedGpuFrames"] = published_gpu_frames_;
        gfx["sharedMetalFrames"] = shared_metal_frames_;
        gfx["sharedEventFrames"] = shared_event_frames_;
        gfx["sharedDmaBufFrames"] = shared_dmabuf_frames_;
        gfx["metalPresents"] = metal_presents_.load();
        const auto path = present_path_.load(std::memory_order_relaxed);
        gfx["presentFallbackReason"] = "";
        switch (path) {
            case PresentPath::Inactive: gfx["presentPath"] = "inactive"; break;
            case PresentPath::Metal: gfx["presentPath"] = "metal"; break;
            case PresentPath::DmaBuf: gfx["presentPath"] = "dma_buf"; break;
            case PresentPath::EglImage: gfx["presentPath"] = "egl_image"; break;
            case PresentPath::Resize: gfx["presentPath"] = "sdl_resize"; break;
            case PresentPath::RgbaUpload:
                gfx["presentPath"] = "sdl_upload";
                gfx["presentFallbackReason"] = "rgba_frame";
                break;
            case PresentPath::PresenterFallback:
                gfx["presentPath"] = "sdl_upload";
                gfx["presentFallbackReason"] = "direct_present_failed";
                break;
        }
        gfx["dmabufPresents"] = dmabuf_presents_.load();
        gfx["sharedEglImageFrames"] = shared_egl_frames_;
        gfx["eglImagePresents"] = egl_image_presents_.load();
#if defined(__linux__)
        gfx["eglImageReadbacks"] = gfx::WindowImage::downloads.load();
#endif
        gfx["rgbaGpuFrames"] = published_gpu_frames_ - shared_metal_frames_ -
                              shared_dmabuf_frames_ - shared_egl_frames_;
        gfx["syncDroppedFrames"] = sync_dropped_frames_;
        gfx["redrawRequests"] = redraw_requests_;
        gfx["rejectedStaleFrames"] = rejected_stale_frames_;
        gfx["commitFailures"] = commit_failures_;
        gfx["recoveredSurfaceLosses"] = recovered_surface_losses_;
        {
            const auto egl_st = gfx::HostEglLayer::instance().stats();
            const auto surf_st = gfx::HostSurfaceRegistry::instance().stats();
            const auto st_st = gfx::HostSurfaceTextureRegistry::instance().stats();
            json::Value::Object gles;
            gles["renderer"] = egl_st.renderer;
            gles["version"] = egl_st.version;
            gles["transfer"] = surf_st.gles.path;
            gles["fallbackReason"] = surf_st.gles.fallback;
            gles["shadowLodFilter"] = egl_st.rules.filter_shadow_lod;
            gles["finishOffscreenPass"] = egl_st.rules.finish_offscreen_pass;
            gles["emulateExternalTexture"] = egl_st.rules.emulate_external_texture;
            gfx["guestGles"] = json::Value(std::move(gles));
            json::Value::Object vk;
            const auto* caps = gfx::probed_vulkan_capabilities();
            vk["probed"] = caps != nullptr;
            if (caps) {
                vk["apiVersion"] = static_cast<int64_t>(caps->api_version);
                vk["hardwareLevel"] = static_cast<int64_t>(caps->hardware_level);
                vk["probeDevice"] = caps->device;
                vk["probeType"] = caps->type;
                vk["probeReason"] = caps->reason;
            }
            vk["device"] = surf_st.vulkan_device;
            vk["type"] = surf_st.vulkan_type;
            vk["transfer"] = surf_st.vulkan.path;
            vk["fallbackReason"] = surf_st.vulkan.fallback;
            gfx["guestVulkan"] = json::Value(std::move(vk));
            gfx["liveEglContexts"] = egl_st.live_contexts;
            gfx["liveEglSurfaces"] = egl_st.live_surfaces;
            gfx["eglSwaps"] = egl_st.swap_count;
            gfx["liveSurfaceTextures"] = st_st.live_surface_textures;
            gfx["liveChildSurfaces"] = surf_st.live_child_surfaces;
            gfx["childFramesPublished"] = surf_st.child_frames_published;
            gfx["vulkanSharedFrames"] = surf_st.vulkan_shared_frames;
            gfx["vulkanReadbacks"] = surf_st.vulkan_readbacks;
            gfx["glesSharedFrames"] = surf_st.gles_shared_frames;
            gfx["glesReadbacks"] = surf_st.gles_readbacks;
            gfx["glesAsyncFrames"] = surf_st.gles_async_frames;
            gfx["gpuAcquireWaits"] = surf_st.gpu_acquire_waits;
            gfx["bufferClientWaits"] = surf_st.buffer_client_waits;
            gfx["gpuBufferDraws"] = surf_st.gpu_buffer_draws;
            gfx["rasterBufferDraws"] = surf_st.raster_buffer_draws;
            gfx["bufferReadbacks"] = surf_st.buffer_readbacks;
            gfx["bufferDrawFailures"] = surf_st.buffer_draw_failures;
        }
        if (!graphics_telemetry_.fallback_reason.empty()) {
            gfx["fallbackReason"] = graphics_telemetry_.fallback_reason;
        } else {
            gfx["fallbackReason"] = json::Value(nullptr);
        }
        obj["graphics"] = json::Value(std::move(gfx));
    }
    obj["nativeBridgeVersion"] = static_cast<int64_t>(native_bridge_version_);
    if (libartlet_nb_.is_open()) {
        using NbTelemetryFn = size_t (*)(char*, size_t);
        if (auto tel_fn = reinterpret_cast<NbTelemetryFn>(
                libartlet_nb_.symbol("artlet_nb_get_telemetry_json", nullptr))) {
            size_t needed = tel_fn(nullptr, 0);
            std::string raw(needed + 1, '\0');
            tel_fn(raw.data(), raw.size());
            raw.resize(needed);
            json::Value parsed;
            if (json::parse(raw, parsed) && parsed.is_array()) {
                obj["guestModules"] = std::move(parsed);
            }
        }
    }
    return json::Value(std::move(obj));
}

bool ArtRuntimeBackend::debug_snapshot(RuntimeDebugSnapshot* out) const {
    if (!out) return false;
    RuntimeDebugSnapshot snap{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        snap.display_width = display_width_;
        snap.display_height = display_height_;
        snap.display_dpi = display_dpi_;
        snap.freeform_mode = freeform_mode_;
        snap.controlled_clock = (clock_.mode() == ARTLET_CLOCK_CONTROLLED);
        snap.network_online = network_online_;
        snap.network_latency_ms = network_latency_ms_;
        snap.package_name = package_name_;
        snap.activity_name = activity_name_;
        snap.renderer_selected = graphics_telemetry_.selected;
        snap.active_window_renderer = active_window_renderer_;
        snap.gl_renderer = graphics_telemetry_.gl_renderer;
        snap.sync_dropped_frames = sync_dropped_frames_;
    }
    HwuiStats hw{};
    hwui_bridge_.get_stats(&hw);
    if (hw.gl_renderer[0] != '\0') {
        snap.gl_renderer = hw.gl_renderer;
    }
    snap.hw_dropped_frames = hw.dropped_frames;
    snap.readback_ms_p50 = hw.readback_ms_p50;
    snap.live_gpu_surfaces = art::live_gpu_surface_count();
    {
        const auto egl_st = gfx::HostEglLayer::instance().stats();
        const auto surf_st = gfx::HostSurfaceRegistry::instance().stats();
        const auto st_st = gfx::HostSurfaceTextureRegistry::instance().stats();
        snap.live_egl_contexts = egl_st.live_contexts;
        snap.live_child_surfaces = surf_st.live_child_surfaces;
        snap.live_surface_textures = st_st.live_surface_textures;
    }
    *out = std::move(snap);
    return true;
}

json::Value ArtRuntimeBackend::frame_stats_json(bool reset, bool include_samples) {
    auto& tel = gfx::FrameTelemetry::instance();
    if (reset) {
        uint64_t gen = tel.reset();
        json::Value::Object obj;
        obj["cleared"] = true;
        obj["enabled"] = tel.enabled();
        obj["resetGeneration"] = gen;
        return json::Value(std::move(obj));
    }
    return tel.build_stats_json(include_samples);
}

void ArtRuntimeBackend::set_frame_commit_listener(FrameCommitListener listener) {
    std::lock_guard<std::mutex> lock(listener_mu_);
    frame_commit_listener_ = std::move(listener);
}

void ArtRuntimeBackend::set_pointer_icon_listener(PointerIconListener listener) {
    std::lock_guard<std::mutex> lock(listener_mu_);
    pointer_icon_listener_ = std::move(listener);
}

void ArtRuntimeBackend::set_ime_focus_rect_listener(ImeFocusRectListener listener) {
    std::lock_guard<std::mutex> lock(listener_mu_);
    ime_focus_rect_listener_ = std::move(listener);
}

void ArtRuntimeBackend::set_clipboard_listener(ClipboardListener listener) {
    std::lock_guard<std::mutex> lock(listener_mu_);
    clipboard_listener_ = std::move(listener);
}

void ArtRuntimeBackend::set_display_resize_listener(DisplayResizeListener listener) {
    std::lock_guard<std::mutex> lock(listener_mu_);
    display_resize_listener_ = std::move(listener);
}

void ArtRuntimeBackend::set_app_icon_listener(AppIconListener listener) {
    std::lock_guard<std::mutex> lock(listener_mu_);
    app_icon_listener_ = std::move(listener);
}

bool ArtRuntimeBackend::handles_resize_in_place() const {
    return handles_resize_in_place_atomic_.load(std::memory_order_acquire);
}

void ArtRuntimeBackend::on_java_display_changed(uint32_t width,
                                                uint32_t height,
                                                uint32_t dpi,
                                                bool freeform,
                                                bool handles_resize_in_place) {
    handles_resize_in_place_atomic_.store(handles_resize_in_place, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mu_);
    if (width > 0) display_width_ = width;
    if (height > 0) display_height_ = height;
    if (dpi > 0) display_dpi_ = dpi;
    freeform_mode_ = freeform;
    handles_resize_in_place_ = handles_resize_in_place;
}

void ArtRuntimeBackend::on_java_set_pointer_icon(int32_t pointer_icon_type) {
    PointerIconListener cb;
    {
        std::lock_guard<std::mutex> lock(listener_mu_);
        cb = pointer_icon_listener_;
    }
    if (cb) cb(pointer_icon_type);
}

void ArtRuntimeBackend::on_java_set_ime_focus_rect(int32_t left, int32_t top, int32_t right, int32_t bottom) {
    ImeFocusRectListener cb;
    {
        std::lock_guard<std::mutex> lock(listener_mu_);
        cb = ime_focus_rect_listener_;
    }
    if (cb) cb(ImeFocusRect{left, top, right, bottom});
}

std::string ArtRuntimeBackend::on_java_get_host_clipboard_text() const {
    std::lock_guard<std::mutex> lock(clipboard_mu_);
    return host_clipboard_text_;
}

void ArtRuntimeBackend::on_java_set_host_clipboard_text(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(clipboard_mu_);
        host_clipboard_text_ = text;
    }
    ClipboardListener cb;
    {
        std::lock_guard<std::mutex> lock(listener_mu_);
        cb = clipboard_listener_;
    }
    if (cb) cb(text);
}

void ArtRuntimeBackend::sync_host_clipboard(const std::string& text_value) {
    {
        std::lock_guard<std::mutex> lock(clipboard_mu_);
        host_clipboard_text_ = text_value;
    }
    BootstrapCall call(*this, nullptr);
    if (!call.env) return;
    auto mid = call.method("onHostClipboardChanged", "(Ljava/lang/String;)V", nullptr);
    if (!mid) return;
    jstring jtext = call.env->NewStringUTF(text_value.c_str());
    if (call.exception("failed to create clipboard string", nullptr)) return;
    call.env->CallStaticVoidMethod(call.cls, mid, jtext);
    call.env->DeleteLocalRef(jtext);
    call.exception("exception in onHostClipboardChanged", nullptr);
}

void ArtRuntimeBackend::notify_frame_committed(uint64_t frame_id) {
    std::lock_guard<std::mutex> lock(listener_mu_);
    if (frame_commit_listener_) {
        frame_commit_listener_(frame_id);
    }
}

void ArtRuntimeBackend::notify_display_refresh_rate(float refresh_hz) {
    BootstrapCall call(*this, nullptr);
    if (!call.env) return;
    if (auto mid = call.method("onHostDisplayRefreshRateChanged", "(F)V", nullptr)) {
        call.env->CallStaticVoidMethod(call.cls, mid, static_cast<jfloat>(refresh_hz));
        call.exception("exception in onHostDisplayRefreshRateChanged", nullptr);
    }
}

void ArtRuntimeBackend::set_display_paused(bool paused) {
    BootstrapCall call(*this, nullptr);
    if (!call.env) {
        gfx::HostVsyncEngine::instance().set_paused(paused);
        cv_.notify_all();
        return;
    }
    if (auto mid = call.method("setDisplayPaused", "(Z)V", nullptr)) {
        call.env->CallStaticVoidMethod(call.cls, mid, paused ? JNI_TRUE : JNI_FALSE);
        call.exception("exception in setDisplayPaused", nullptr);
    } else {
        gfx::HostVsyncEngine::instance().set_paused(paused);
    }
    cv_.notify_all();
}

void ArtRuntimeBackend::trim_memory(int32_t level) {
    BootstrapCall call(*this, nullptr);
    if (!call.env) return;
    if (auto mid = call.method("dispatchTrimMemory", "(I)V", nullptr)) {
        call.env->CallStaticVoidMethod(call.cls, mid, static_cast<jint>(level));
        call.exception("exception in dispatchTrimMemory", nullptr);
    }
}

artlet_status_t ArtRuntimeBackend::start_activity(const std::string& action,
                                                  const std::string& data_uri,
                                                  const std::string& component,
                                                  std::string* out_detail,
                                                  std::string* error) {
    BootstrapCall call(*this, error);
    if (!call.env) return call.status;
    auto mid = call.method(
        "startActivityFromShell",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
        error);
    if (!mid) return ARTLET_ERR_UNSUPPORTED;
    jstring j_act = call.env->NewStringUTF(action.c_str());
    jstring j_uri = call.env->NewStringUTF(data_uri.c_str());
    jstring j_cmp = call.env->NewStringUTF(component.c_str());
    auto j_res = static_cast<jstring>(
        call.env->CallStaticObjectMethod(call.cls, mid, j_act, j_uri, j_cmp));
    call.env->DeleteLocalRef(j_act);
    call.env->DeleteLocalRef(j_uri);
    call.env->DeleteLocalRef(j_cmp);
    if (call.exception("exception in startActivityFromShell", error)) {
        return ARTLET_ERR_EXECUTION;
    }
    std::string res = art::to_string(call.env, j_res);
    if (j_res) call.env->DeleteLocalRef(j_res);
    if (res.rfind("OK:", 0) == 0) {
        if (out_detail) *out_detail = res.substr(3);
        return ARTLET_OK;
    }
    if (error) {
        *error = res.rfind("ERR:", 0) == 0 ? res.substr(4) : "startActivity failed";
    }
    return ARTLET_ERR_EXECUTION;
}

bool ArtRuntimeBackend::is_controlled_clock() const {
    std::lock_guard<std::mutex> lock(mu_);
    return clock_.mode() == ARTLET_CLOCK_CONTROLLED;
}

}  // namespace artlet::runtime
