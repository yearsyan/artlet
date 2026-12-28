#include "agent/json.hpp"
#include "graphics/host_egl.hpp"
#include "graphics/host_surface_registry.hpp"
#include "platform/startup_trace.hpp"
#include "platform/system_properties.hpp"
#include "runtime/art_jni.hpp"
#include "runtime/camera/camera_frame_source.hpp"
#include "runtime/virtual_files_jni.hpp"
#include "cli/cli_config.hpp"
#include "runtime/opengl_jni.hpp"
#include "shell/shell_host.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <future>
#include <string_view>

namespace artlet::runtime {

namespace {

// Only libcore ZIP and file APIs are ready here. Never load Android framework
// classes on the workers before libandroid_runtime has registered its JNI.
void start_apk_preparation(JNIEnv* env, const std::string& apk, const std::string& data,
                           const std::string& abi) {
    const char* enabled = std::getenv("ARTLET_APK_PREPARE");
    if (apk.empty() || data.empty() || (enabled && std::string_view(enabled) == "0")) return;
    if (env->PushLocalFrame(4) < 0) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    jclass cls = env->FindClass("dev/artlet/bootstrap/ApkCodeCache");
    auto start = cls ? env->GetStaticMethodID(cls, "start",
            "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V") : nullptr;
    if (start) {
        jstring path = env->NewStringUTF(apk.c_str());
        jstring dir = path ? env->NewStringUTF(data.c_str()) : nullptr;
        jstring arch = dir ? env->NewStringUTF(abi.c_str()) : nullptr;
        if (arch) {
            startup::mark("apk_prepare_begin");
            env->CallStaticVoidMethod(cls, start, path, dir, arch);
        }
    }
    // An older framework jar still does synchronous extraction in runApk.
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->PopLocalFrame(nullptr);
}

// Opt-in diagnostic hook (ARTLET_DUMP_JNI=<path>) to record every JNI method
// registered via RegisterNatives during VM/runtime initialization. Zero cost when unset.
struct ScopedJniDumpHook {
    using Table = std::remove_const_t<std::remove_pointer_t<decltype(JNIEnv::functions)>>;
    inline static thread_local const Table* orig_ = nullptr;
    inline static thread_local std::ofstream* out_ = nullptr;
    inline static thread_local const char* phase_ = "runtime";

    JNIEnv* env_ = nullptr;
    Table patched_{};
    std::ofstream file_;
    bool active_ = false;

    explicit ScopedJniDumpHook(JNIEnv* env) : env_(env) {
        const char* path = std::getenv("ARTLET_DUMP_JNI");
        if (!path || !path[0] || !env_) return;
        file_.open(path, std::ios::out | std::ios::trunc);
        if (!file_.is_open()) return;
        orig_ = env_->functions;
        patched_ = *orig_;
        patched_.RegisterNatives = &hook_register_natives;
        out_ = &file_;
        phase_ = "runtime_pack";
        env_->functions = &patched_;
        active_ = true;
    }

    void set_phase(const char* p) {
        if (active_) phase_ = p;
    }

    ~ScopedJniDumpHook() {
        if (!active_) return;
        env_->functions = orig_;
        file_.flush();
        orig_ = nullptr;
        out_ = nullptr;
    }

    static jint JNICALL hook_register_natives(JNIEnv* env,
                                              jclass type,
                                              const JNINativeMethod* methods,
                                              jint count) {
        const jint rc = orig_->RegisterNatives(env, type, methods, count);
        if (rc == JNI_OK && out_ && type && methods && count > 0 && !orig_->ExceptionCheck(env)) {
            std::string cls_name = "<unknown>";
            if (orig_->PushLocalFrame(env, 8) == JNI_OK) {
                jclass c_cls = orig_->FindClass(env, "java/lang/Class");
                jmethodID get_name =
                    c_cls ? orig_->GetMethodID(env, c_cls, "getName", "()Ljava/lang/String;") : nullptr;
                jstring jn = get_name ? static_cast<jstring>(orig_->CallObjectMethod(env, type, get_name))
                                      : nullptr;
                if (jn && !orig_->ExceptionCheck(env)) {
                    const char* utf = orig_->GetStringUTFChars(env, jn, nullptr);
                    if (utf) {
                        cls_name = utf;
                        orig_->ReleaseStringUTFChars(env, jn, utf);
                    }
                }
                if (orig_->ExceptionCheck(env)) orig_->ExceptionClear(env);
                orig_->PopLocalFrame(env, nullptr);
            }
            for (jint i = 0; i < count; ++i) {
                if (methods[i].name && methods[i].signature) {
                    (*out_) << phase_ << '\t' << cls_name << '\t' << methods[i].name << '\t'
                            << methods[i].signature << '\n';
                }
            }
        }
        return rc;
    }
};

std::string android_abi64_from_host(const std::string& host_abi) {
    if (host_abi.find("aarch64") != std::string::npos || host_abi.find("arm64") != std::string::npos) {
        return "arm64-v8a";
    }
    return "x86_64";
}

void apply_device_identity_overrides(const std::filesystem::path& data_dir,
                                     std::vector<std::pair<std::string, std::string>>& props) {
    std::filesystem::path cfg_path;
    if (const char* env_cfg = std::getenv("ARTLET_DEVICE_CONFIG"); env_cfg && env_cfg[0] != '\0') {
        cfg_path = env_cfg;
    } else if (!data_dir.empty()) {
        std::filesystem::path candidate = data_dir / "device-env.json";
        if (std::filesystem::is_regular_file(candidate)) {
            cfg_path = std::move(candidate);
        }
    }
    if (cfg_path.empty() || !std::filesystem::is_regular_file(cfg_path)) {
        return;
    }
    std::ifstream ifs(cfg_path, std::ios::in | std::ios::binary);
    if (!ifs) {
        return;
    }
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    json::Value root;
    std::string parse_err;
    if (!json::parse(raw, root, &parse_err) || !root.is_object() || !root.has("device")) {
        if (!parse_err.empty()) {
            std::fprintf(stderr, "[Artlet][DeviceConfig] Warning parsing %s: %s\n",
                         cfg_path.string().c_str(), parse_err.c_str());
        }
        return;
    }
    const json::Value& dev = root.get("device");
    if (!dev.is_object()) {
        return;
    }

    auto set_prop = [&](const std::string& key, const std::string& val) {
        for (auto& [k, v] : props) {
            if (k == key) {
                v = val;
                return;
            }
        }
        props.emplace_back(key, val);
    };
    auto get_prop = [&](const std::string& key, const std::string& fallback) -> std::string {
        for (const auto& [k, v] : props) {
            if (k == key) return v;
        }
        return fallback;
    };
    auto map_field = [&](const char* json_key, const char* prop_key) -> bool {
        if (dev.has(json_key) && dev.get(json_key).is_string() && !dev.get(json_key).as_string().empty()) {
            set_prop(prop_key, dev.get(json_key).as_string());
            return true;
        }
        return false;
    };

    bool changed_fp_part = false;
    changed_fp_part |= map_field("brand", "ro.product.brand");
    map_field("manufacturer", "ro.product.manufacturer");
    map_field("model", "ro.product.model");
    changed_fp_part |= map_field("device", "ro.product.device");
    changed_fp_part |= map_field("product", "ro.product.name");
    map_field("hardware", "ro.hardware");
    map_field("board", "ro.product.board");
    changed_fp_part |= map_field("buildId", "ro.build.id");
    changed_fp_part |= map_field("id", "ro.build.id");
    map_field("display", "ro.build.display.id");
    changed_fp_part |= map_field("incremental", "ro.build.version.incremental");
    if (map_field("release", "ro.build.version.release")) {
        set_prop("ro.build.version.release_or_codename", dev.get("release").as_string());
        changed_fp_part = true;
    }
    map_field("securityPatch", "ro.build.version.security_patch");
    changed_fp_part |= map_field("type", "ro.build.type");
    changed_fp_part |= map_field("tags", "ro.build.tags");
    map_field("host", "ro.build.host");
    map_field("user", "ro.build.user");
    map_field("bootloader", "ro.bootloader");
    map_field("serial", "ro.serialno");
    map_field("sku", "ro.boot.hardware.sku");
    map_field("odmSku", "ro.boot.product.hardware.sku");
    map_field("socManufacturer", "ro.soc.manufacturer");
    map_field("socModel", "ro.soc.model");
    map_field("locale", "persist.sys.locale");

    if (!map_field("fingerprint", "ro.build.fingerprint") && changed_fp_part) {
        const std::string fp = get_prop("ro.product.brand", "Artlet") + "/"
            + get_prop("ro.product.name", "artlet") + "/"
            + get_prop("ro.product.device", "generic") + ":"
            + get_prop("ro.build.version.release", "17") + "/"
            + get_prop("ro.build.id", "ARTLET") + "/"
            + get_prop("ro.build.version.incremental", "1") + ":"
            + get_prop("ro.build.type", "user") + "/"
            + get_prop("ro.build.tags", "release-keys");
        set_prop("ro.build.fingerprint", fp);
    }

    if (dev.has("properties") && dev.get("properties").is_object()) {
        for (const auto& [k, v] : dev.get("properties").as_object()) {
            if (!k.empty() && v.is_string()) {
                set_prop(k, v.as_string());
            }
        }
    }
}

bool seed_android_system_properties(JNIEnv* env,
                                    const RuntimePackManifest& manifest,
                                    uint32_t dpi,
                                    const std::string& abi64,
                                    bool abilist_already_seeded,
                                    const std::filesystem::path& data_dir,
                                    std::string* error) {
    jclass sp_cls = env->FindClass("android/os/SystemProperties");
    if (!sp_cls) {
        env->ExceptionClear();
        return true;  // Bare libcore runtime pack without framework.jar.
    }
    jmethodID set_mid = env->GetStaticMethodID(
        sp_cls, "set", "(Ljava/lang/String;Ljava/lang/String;)V");
    if (!set_mid) {
        env->ExceptionClear();
        return true;
    }

    const std::string api_str =
        std::to_string(manifest.android_api_level > 0 ? manifest.android_api_level : 37u);
    const std::string api_full_str = api_str + ".0";
    const std::string dpi_str = std::to_string(dpi > 0 ? dpi : kDefaultDisplayDpi);
    const std::string arch = abi64 == "arm64-v8a" ? "arm64" : "x86_64";
    std::vector<std::pair<std::string, std::string>> props = {
        {"ro.product.cpu.abi", abi64},
        {"ro.build.version.sdk", api_str},
        {"ro.build.version.sdk_full", api_full_str},
        {"ro.product.first_api_level", api_str},
        {"ro.vendor.api_level", "202604"},
        {"ro.build.version.release", "17"},
        {"ro.build.version.release_or_codename", "17"},
        {"ro.build.version.codename", "REL"},
        {"ro.build.version.all_codenames", "REL"},
        {"ro.build.version.known_codenames", "REL"},
        {"ro.build.version.min_supported_target_sdk", "24"},
        {"ro.build.version.incremental", "artlet"},
        {"ro.build.id", "ARTLET"},
        {"ro.build.display.id", "ARTLET"},
        {"ro.build.type", "user"},
        {"ro.build.tags", "release-keys"},
        {"ro.build.fingerprint", "artlet/artlet_" + arch + "/generic_" + arch + ":17/ARTLET/1:user/release-keys"},
        {"ro.product.brand", "Artlet"},
        {"ro.product.manufacturer", "Artlet"},
        {"ro.product.model", "Artlet Host"},
        {"ro.product.device", "generic_" + arch},
        {"ro.product.name", "artlet_" + arch},
        {"ro.product.board", "artlet"},
        {"ro.hardware", "artlet"},
        {"ro.boot.verifiedbootstate", "green"},
        {"ro.boot.flash.locked", "1"},
        {"ro.boot.vbmeta.device_state", "locked"},
        {"ro.boot.veritymode", "enforcing"},
        {"ro.boot.warranty_bit", "0"},
        {"ro.secure", "1"},
        {"ro.debuggable", "0"},
        {"ro.oem_unlock_supported", "0"},
        {"sys.oem_unlock_allowed", "0"},
        {"config.disable_cameraservice", "false"},
        {"ro.sf.lcd_density", dpi_str},
        {"persist.sys.locale", "en-US"},
        {"dalvik.vm.heapgrowthlimit", "256m"},
        {"dalvik.vm.heapsize", "512m"},
    };
    if (!abilist_already_seeded) {
        props.emplace_back("ro.product.cpu.abilist", abi64);
        props.emplace_back("ro.product.cpu.abilist64", abi64);
        props.emplace_back("ro.product.cpu.abilist32", "");
    }
    apply_device_identity_overrides(data_dir, props);
    art::camera::CameraSourceRegistry::instance().set_data_dir(data_dir);
    std::string cam_err;
    if (!art::camera::CameraSourceRegistry::instance().reload(&cam_err) && !cam_err.empty()) {
        std::fprintf(stderr, "[Artlet][Camera] Initial device config warning: %s\n", cam_err.c_str());
    }

    for (const auto& [k, v] : props) {
        artlet::platform::set_system_property(k, v);
        jstring jk = env->NewStringUTF(k.c_str());
        jstring jv = env->NewStringUTF(v.c_str());
        env->CallStaticVoidMethod(sp_cls, set_mid, jk, jv);
        env->DeleteLocalRef(jk);
        env->DeleteLocalRef(jv);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            if (error) *error = std::string("failed to seed SystemProperty: ") + k;
            return false;
        }
    }
    return true;
}

}  // namespace

void ArtRuntimeBackend::configure_vm_environment() {
    // Resolve launcher configuration before starting ART. Java and guest
    // native code can both read the process environment after startup.
    webview_plugins_ = webview_engine_ == "none" ? std::filesystem::path{}
            : cli::resolve_webview_plugins(webview_plugins_.string(), pal::executable_dir()).path;
    ::unsetenv("ARTLET_WEBVIEW_PLUGINS");
    // Keep host RTMP ingest configuration out of guest-readable environment variables.
    ::unsetenv("ARTLET_CAMERA_RTMP");
    ::unsetenv("ARTLET_CAMERA_PORT");
    ::unsetenv("ARTLET_CAMERA_FIT");
    ::unsetenv("ARTLET_CAMERA_ROTATION");

    // Configure environment pointers expected by ART / ICU / tzdata before dlopen.
    if (!manifest_.root_dir.empty()) {
        ::setenv("ANDROID_ROOT", manifest_.root_dir.c_str(), 1);
    }
    if (!data_dir_.empty()) {
        std::filesystem::path app_dir = std::filesystem::path(data_dir_) / "app";
        std::error_code ec;
        std::filesystem::create_directories(app_dir / "cache", ec);
        ::setenv("ANDROID_DATA", app_dir.c_str(), 1);
    }
    if (!manifest_.icu_dir.empty() && std::filesystem::exists(manifest_.icu_dir)) {
        ::setenv("ANDROID_I18N_ROOT", manifest_.icu_dir.c_str(), 1);
    }
    if (!manifest_.tzdata_dir.empty() && std::filesystem::exists(manifest_.tzdata_dir)) {
        ::setenv("ANDROID_TZDATA_ROOT", manifest_.tzdata_dir.c_str(), 1);
    }
#if defined(__APPLE__)
    ::setenv("ANDROID_ART_ROOT", manifest_.root_dir.c_str(), 1);
#endif
}

bool ArtRuntimeBackend::init_vm_and_host_runtime(const std::filesystem::path& framework_dex,
                                                 void** out_vm,
                                                 void** out_env,
                                                 std::string* error) {
    std::string dl_err;
    bool nb_enabled = false;
    // Boot classes resolve these JNI libraries by name. Keep asynchronous
    // resolver workers mapped while they wind down during VM teardown.
    const auto exe_dir = pal::executable_dir();
#if defined(__APPLE__)
    constexpr auto host_suffix = ".dylib";
#else
    constexpr auto host_suffix = ".so";
#endif
    auto preload = [&](pal::DynamicLibrary& library, const char* name, bool pin) {
        if (exe_dir.empty()) return;
        auto path = exe_dir / (std::string(name) + host_suffix);
        if (std::filesystem::exists(path)) {
            library.open(path, /*global_symbols=*/true, nullptr, pin);
        }
    };
    preload(libmedia_jni_, "libmedia_jni", false);
    preload(libsoundpool_, "libsoundpool", false);
    preload(libstats_jni_, "libstats_jni", false);
    preload(librs_jni_, "librs_jni", false);
    preload(libaudioeffect_jni_, "libaudioeffect_jni", false);
    preload(libconnectivity_jni_, "libframework-connectivity-jni", true);
    preload(libconnectivity_t_jni_, "libframework-connectivity-tiramisu-jni", true);
    std::string abi64 = android_abi64_from_host(manifest_.host_abi);
    // Configure before ART opens the same pinned image by leaf name.
    const auto nb_name = std::string("libartlet_nb") + host_suffix;
    const auto nb_path = exe_dir.empty() ? std::filesystem::path() : exe_dir / nb_name;
    using HandleCheck = bool (*)(void*);
    using NbConfigureFn = HandleCheck (*)(uint32_t, uint32_t, const char*, const char*);
    constexpr auto configure_name = "artlet_nb_configure_opaque";
    HandleCheck check_handle = nullptr;
    const auto& capabilities = manifest_.capabilities;
    const bool bridge_supported = std::find(capabilities.begin(), capabilities.end(),
                                            "opaque-native-bridge-handles") != capabilities.end();
    if (bridge_supported) {
        if (nb_path.empty() || !std::filesystem::exists(nb_path)) {
            if (error) *error = "Missing " + nb_name + " next to artlet";
            return false;
        }
        if (libartlet_nb_.open(nb_path, /*global_symbols=*/true, &dl_err, /*pin_in_memory=*/true)) {
            if (auto cfg_fn = reinterpret_cast<NbConfigureFn>(
                    libartlet_nb_.symbol(configure_name, nullptr))) {
                const std::string pack_lib64 = (manifest_.root_dir / "lib64").string();
                std::string apk_lib_search;
                if (!target_path_.empty()) {
                    using PreferArm64 = bool (*)(const char*);
                    auto prefer = reinterpret_cast<PreferArm64>(
                        libartlet_nb_.symbol("artlet_nb_prefers_arm64", nullptr));
                    if (prefer && prefer(target_path_.c_str())) abi64 = "arm64-v8a";
                    apk_lib_search = target_path_ + "!/lib/" + abi64;
                }
                const auto api = manifest_.android_api_level > 0 ? manifest_.android_api_level : 37u;
                check_handle = cfg_fn(logical_uid_, api, pack_lib64.c_str(), apk_lib_search.c_str());
                using NbSetShellHooksFn = void (*)(FILE* (*)(const char*, const char*),
                                                   int (*)(FILE*),
                                                   int (*)(const char*));
                if (auto sh_fn = reinterpret_cast<NbSetShellHooksFn>(
                        libartlet_nb_.symbol("artlet_nb_set_shell_hooks", nullptr))) {
                    sh_fn(&shell::VirtualShellHost::app_popen,
                          &shell::VirtualShellHost::app_pclose,
                          &shell::VirtualShellHost::app_system);
                }
                nb_enabled = true;
            } else {
                if (error) *error = std::string("NativeBridge adapter is missing ") + configure_name;
                return false;
            }
        } else {
            if (error) *error = "failed to load " + nb_name + ": " + dl_err;
            return false;
        }
    }

    artlet::startup::mark("bridge_configured");
    // Keep libart.so in RTLD_LOCAL scope: every ART companion DSO already declares
    // DT_NEEDED on libart.so/libartbase.so, while exporting libart's unversioned
    // __jit_debug_descriptor into RTLD_GLOBAL would interpose on Mesa llvmpipe's
    // libLLVM MCJIT GDB registration listener and fault on ART's read-only JIT entries.
    if (!libart_.open(manifest_.libart_path, /*global_symbols=*/false, &dl_err)) {
        if (error) *error = "failed to load libart: " + dl_err;
        return false;
    }
#if defined(__linux__)
    {
        std::lock_guard lock(mu_);
        art_library_loaded_ = true;
    }
    cv_.notify_all();
#endif

    if (nb_enabled) {
        // Check the binary as well as the manifest before any opaque handle
        // can reach the Host ART dlsym fallback.
        using SetHandleCheck = void (*)(HandleCheck);
        auto install = reinterpret_cast<SetHandleCheck>(
                libart_.symbol("ArtletSetNativeBridgeHandleCheck", nullptr));
        if (!install || !check_handle) {
            if (error) *error = "Host ART and NativeBridge disagree on opaque handle support";
            return false;
        }
        install(check_handle);
#if defined(__APPLE__) && defined(__aarch64__)
        if (auto set_standalone = reinterpret_cast<void (*)(bool)>(
                libartlet_nb_.symbol("artlet_nb_set_standalone_process", nullptr))) {
            set_standalone(is_standalone_process());
        }
        if (auto set_sigchain = reinterpret_cast<void (*)(void*)>(
                libartlet_nb_.symbol("artlet_nb_set_art_sigchain_add", nullptr))) {
            set_sigchain(libart_.symbol("AddSpecialSignalHandlerFn", nullptr));
        }
#endif
    }

    // Keep the platform crypto provider mapped until process exit (RTLD_NODELETE) because BoringSSL registers
    // pthread TLS destructors (bssl::thread_local_destructor) that execute when threads exit AFTER
    // ART's DestroyJavaVM() calls dlclose() on JNI libraries. Protects VM teardown.
    {
#if defined(__APPLE__)
        const auto crypto_path = manifest_.root_dir / "lib64" / "libjavacrypto.dylib";
#else
        const auto crypto_path = manifest_.root_dir / "lib64" / "libjavacrypto.so";
#endif
        if (std::filesystem::exists(crypto_path)) {
            if (!libjavacrypto_.open(crypto_path, /*global_symbols=*/false, &dl_err,
                                     /*pin_in_memory=*/true)) {
                if (error) *error = "failed to load " + crypto_path.string() + ": " + dl_err;
                return false;
            }
        }
    }

    using CreateJavaVMFn = jint (*)(JavaVM**, JNIEnv**, void*);
    auto create_vm = reinterpret_cast<CreateJavaVMFn>(libart_.symbol("JNI_CreateJavaVM", &dl_err));
    if (!create_vm) {
        if (error) *error = "JNI_CreateJavaVM symbol not found in libart: " + dl_err;
        return false;
    }

    std::vector<std::string> opt_strings;
    std::string bcp = manifest_.join_bootclasspath();
    if (!framework_dex.empty()) {
        if (!bcp.empty()) bcp += ":";
        bcp += framework_dex.string();
    }
    if (!bcp.empty()) {
        opt_strings.push_back("-Xbootclasspath:" + bcp);
    }
#if defined(__APPLE__)
    {
        const auto& caps = manifest_.capabilities;
        const bool offscreen = std::find(caps.begin(), caps.end(), "offscreen-activity") != caps.end();
        opt_strings.emplace_back(offscreen ? "-Dartlet.offscreen_activity=true"
                                           : "-Dartlet.application_only=true");
    }
    // Darwin packs select JIT or interpreter mode through extraVmArgs.
#else
    opt_strings.push_back("-Xusejit:true");
#endif
    if (!data_dir_.empty()) {
        const auto app_dir = std::filesystem::absolute(data_dir_) / "app";
        const auto cache_dir = app_dir / "cache";
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        opt_strings.push_back("-Djava.io.tmpdir=" + cache_dir.string());
        opt_strings.push_back("-Duser.home=" + app_dir.string());
        opt_strings.push_back("-Duser.dir=" + app_dir.string());
    }
    if (nb_enabled) {
        // Non-Zygote Host ART requires BOTH -XX:NativeBridge=<soname> and -Xforce-nb-testing;
        // otherwise Runtime::Start() unloads the native bridge before app execution.
        opt_strings.emplace_back("-Dartlet.native_bridge=true");
        opt_strings.push_back("-XX:NativeBridge=" + nb_name);
        opt_strings.push_back("-Xforce-nb-testing");
    }
    if (!manifest_.core_native_classes.empty()) {
        auto classes = manifest_.core_native_classes;
#ifdef __linux__
        // The Linux HostRuntime already contains these AOSP JNI tables.
        // Older packs enable InputQueue but omit its channel peers.
        if (std::find(classes.begin(), classes.end(), "android.view.InputQueue") != classes.end()) {
            for (auto* cls : {"android.view.InputChannel", "android.view.InputEventReceiver"})
                if (std::find(classes.begin(), classes.end(), cls) == classes.end())
                    classes.emplace_back(cls);
        }
#endif
        opt_strings.push_back("-Dcore_native_classes=" +
                              RuntimePackManifest::join_csv(classes));
    }
    if (!manifest_.graphics_native_classes.empty()) {
        opt_strings.push_back("-Dgraphics_native_classes=" +
                              RuntimePackManifest::join_csv(manifest_.graphics_native_classes));
    }
    if (!manifest_.icu_data_file.empty() && std::filesystem::exists(manifest_.icu_data_file)) {
        opt_strings.push_back("-Dicu.data.path=" + manifest_.icu_data_file.string());
    }
    if (!manifest_.root_dir.empty()) {
        opt_strings.push_back("-Dartlet.runtime_pack=" + manifest_.root_dir.string());
    }
    if (!manifest_.fonts_dir.empty() && std::filesystem::exists(manifest_.fonts_dir)) {
        opt_strings.push_back("-Dartlet.fonts_dir=" + manifest_.fonts_dir.string());
    }
    if (!manifest_.framework_res_path.empty() && std::filesystem::exists(manifest_.framework_res_path)) {
        opt_strings.push_back("-Dartlet.framework_res=" + manifest_.framework_res_path.string());
    }
    if (!data_dir_.empty()) {
        opt_strings.push_back("-Dartlet.data_dir=" + data_dir_);
    }
    opt_strings.push_back(std::string("-Dartlet.window_mode=") + (freeform_mode_ ? "freeform" : "fixed"));

    opt_strings.push_back("-Dartlet.compat=" + compat_mode_);
    opt_strings.push_back("-Dartlet.host_abi=" + manifest_.host_abi);
    opt_strings.push_back("-Dartlet.android_api=" + std::to_string(manifest_.android_api_level));
    std::string webview = webview_engine_;
    if (webview == "auto" && !webview_plugins_.empty()) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(
                webview_plugins_ / "webview-system" / "webview.apk", ec)) webview = "system";
    }
    opt_strings.push_back("-Dartlet.webview=" + webview);
    if (!packages_dir_.empty()) {
        opt_strings.push_back("-Dartlet.packages_dir=" + packages_dir_.string());
    }

    // Expose both executable directory (e.g. libstats_jni.so) and Runtime Pack lib64 to System.loadLibrary().
    {
        std::string lib_path = exe_dir.string();
        std::filesystem::path pack_lib64 = manifest_.root_dir / "lib64";
        if (std::filesystem::exists(pack_lib64)) {
            if (!lib_path.empty()) lib_path += ":";
            lib_path += pack_lib64.string();
        }
        if (!lib_path.empty()) {
            opt_strings.push_back("-Djava.library.path=" + lib_path);
        }
    }

    // Keep -Xbootclasspath-locations aligned 1:1 with resolved -Xbootclasspath paths so
    // VMClassLoader.createBootClassPathUrlHandlers() can open entries cleanly.
    for (const auto& extra : manifest_.extra_vm_args) {
        if (extra.rfind("-Xbootclasspath-locations:", 0) == 0 && !bcp.empty()) {
            opt_strings.push_back("-Xbootclasspath-locations:" + bcp);
        } else if (extra.rfind("-Ximage:", 0) == 0 && extra.size() > 8 &&
                   extra.find(':', 8) == std::string::npos && extra[8] != '/') {
            // ART inserts the ISA directory between the location and filename.
            opt_strings.push_back("-Ximage:" + (manifest_.root_dir / extra.substr(8)).string());
        } else {
            opt_strings.push_back(extra);
        }
    }

#if defined(__APPLE__)
    // SemiSpace stops all mutators on allocation failure. Give the stock
    // Darwin heap more allocation headroom between copies without changing
    // its maximum, collector, initial commitment or custom pack policies.
    const auto& args = manifest_.extra_vm_args;
    if (std::find(args.begin(), args.end(), "-Xgc:SS") != args.end() &&
        std::find(args.begin(), args.end(), "-Xmx256m") != args.end() &&
        std::none_of(args.begin(), args.end(), [](std::string_view arg) {
            return arg.starts_with("-XX:Heap") || arg.starts_with("-XX:ForegroundHeapGrowthMultiplier");
        })) {
        opt_strings.emplace_back("-XX:HeapMinFree=48m");
        opt_strings.emplace_back("-XX:HeapMaxFree=64m");
    }
#endif
    const char* trace_art = std::getenv("ARTLET_TRACE_ART_STARTUP");
    if (startup::enabled() && trace_art && std::string_view(trace_art) == "1") {
        opt_strings.emplace_back("-verbose:startup");
    }

    std::vector<JavaVMOption> options;
    options.reserve(opt_strings.size());
    for (auto& s : opt_strings) {
        JavaVMOption opt{};
        opt.optionString = s.data();
        opt.extraInfo = nullptr;
        options.push_back(opt);
    }

    JavaVMInitArgs vm_args{};
    vm_args.version = JNI_VERSION_1_6;
    vm_args.nOptions = static_cast<jint>(options.size());
    vm_args.options = options.data();
    vm_args.ignoreUnrecognized = JNI_TRUE;

    HwuiGlProbeResult probe{};
    auto probe_gl = [&] {
        startup::mark("gl_probe_begin");
        bool ok = false;
#if defined(__linux__)
        // Only the probe worker waits for SDL. VM boot continues concurrently.
        if (hwui_bridge_.supports_window_gl()) {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return !window_preparing_; });
            lock.unlock();
            if (auto* display = gfx::WindowImage::sdl_display.load()) {
                ok = hwui_bridge_.prepare_window_gl(&probe, display) &&
                     gfx::HostEglLayer::instance().use_window_display(display);
                if (!ok) gfx::WindowImage::sdl_display = nullptr;
            }
        }
#endif
        if (!ok) ok = hwui_bridge_.probe_gl(&probe);
        startup::mark("gl_probe_end");
        return ok;
    };
    std::future<bool> pending_probe;
    const bool has_android_runtime =
        (!manifest_.core_native_classes.empty() || !manifest_.graphics_native_classes.empty()) &&
        !manifest_.libandroid_runtime_path.empty() &&
        std::filesystem::exists(manifest_.libandroid_runtime_path);
#if defined(__APPLE__)
    // Darwin links the host HWUI bridge into libandroid_runtime_artlet.dylib, which has no
    // dependency on a started ART VM until JNI_OnLoad. Open it and start the ANGLE Metal probe
    // before JNI_CreateJavaVM so probe latency overlaps VM initialization (matching Linux).
    bool runtime_preloaded = false;
    if (has_android_runtime) {
        if (!libandroid_runtime_.open(manifest_.libandroid_runtime_path, /*global_symbols=*/false, &dl_err)) {
            if (error) *error = "failed to load libandroid_runtime: " + dl_err;
            return false;
        }
        runtime_preloaded = true;
        hwui_bridge_.bind(libandroid_runtime_, nullptr);
        if (renderer_mode_ != RendererMode::Cpu && hwui_bridge_.bound() &&
            manifest_.graphics.supports_backend("ganesh-gles")) {
            pending_probe = std::async(std::launch::async | std::launch::deferred, probe_gl);
        }
    }
#else
    // This bridge has no JNI dependency. Keep the smoke readback and the
    // normal auto/forced policy, but overlap the probe with VM initialization.
    const auto hwui_path = manifest_.root_dir / "lib64/libhwui_artlet.so";
    auto bind_hwui = [&] {
        return std::filesystem::exists(hwui_path) &&
               libhwui_artlet_.open(hwui_path, /*global_symbols=*/false, nullptr) &&
               hwui_bridge_.bind(libhwui_artlet_, nullptr);
    };
    if (renderer_mode_ != RendererMode::Cpu &&
        manifest_.graphics.supports_backend("ganesh-gles") && bind_hwui()) {
        pending_probe = std::async(std::launch::async | std::launch::deferred, probe_gl);
    }
#endif
    JavaVM* vm = nullptr;
    JNIEnv* env = nullptr;
    artlet::startup::mark("vm_begin");
    jint rc = create_vm(&vm, &env, &vm_args);
    if (rc != JNI_OK || !vm || !env) {
        if (error) *error = "JNI_CreateJavaVM failed with code " + std::to_string(rc);
        return false;
    }

    artlet::startup::mark("vm_created");
    // Because ignoreUnrecognized is JNI_TRUE, explicitly verify NativeBridge v9 initialized.
    if (nb_enabled) {
        using NbIsInitFn = bool (*)();
        auto is_init = reinterpret_cast<NbIsInitFn>(
            libartlet_nb_.symbol("artlet_nb_is_initialized", nullptr));
        if (!is_init || !is_init()) {
            if (error) {
                *error = "NativeBridge (" + nb_name + ") failed to initialize during JNI_CreateJavaVM";
            }
            vm->DestroyJavaVM();
            return false;
        }
        native_bridge_version_ = 9;
    }

    art::VmOwner owner(vm);
    start_apk_preparation(env, target_path_, data_dir_, abi64);
    // Load the Runtime Pack framework library and invoke JNI_OnLoad.
    bool abilist_seeded_via_libbase = false;
    if (has_android_runtime) {
        // Keep libandroid_runtime in RTLD_LOCAL scope so AOSP libc++.so and framework
        // symbols never leak into host Mesa/EGL/LLVM drivers loaded later.
#if defined(__APPLE__)
        if (!runtime_preloaded &&
            !libandroid_runtime_.open(manifest_.libandroid_runtime_path, /*global_symbols=*/false, &dl_err)) {
            if (error) *error = "failed to load libandroid_runtime: " + dl_err;
            return false;
        }
#else
        if (!libandroid_runtime_.open(manifest_.libandroid_runtime_path, /*global_symbols=*/false, &dl_err)) {
            if (error) *error = "failed to load libandroid_runtime: " + dl_err;
            return false;
        }
#endif

        artlet::startup::mark("runtime_loaded");
        // Negotiate Artlet HWUI graphics renderer policy BEFORE HostRuntime JNI_OnLoad
        // (and before LayoutlibLoader::init_android_graphics() locks HWUI pipeline selection).
        graphics_telemetry_ = GraphicsTelemetry{};
        graphics_telemetry_.requested = renderer_mode_name(renderer_mode_);
        graphics_telemetry_.selected = "cpu";
        graphics_telemetry_.pipeline = "skia-cpu";
#if defined(__APPLE__)
        // Darwin links the host HWUI objects into the JNI runtime. Older
        // software-only packs have no bridge and still work in cpu/auto.
        if (!hwui_bridge_.bound()) hwui_bridge_.bind(libandroid_runtime_, nullptr);
#else
        if (!hwui_bridge_.bound()) bind_hwui();
#endif
        if (renderer_mode_ == RendererMode::Cpu) {
            if (hwui_bridge_.bound()) {
                hwui_bridge_.configure_renderer(kHwuiRendererCpu);
            }
        } else {
            if (!hwui_bridge_.bound() || !manifest_.graphics.supports_backend("ganesh-gles")) {
                const std::string reason =
                    "Runtime Pack lacks a compatible Ganesh GLES bridge";
                if (renderer_mode_ == RendererMode::Gpu) {
                    if (error) *error = "GPU renderer requested but unavailable: " + reason;
                    return false;
                }
                graphics_telemetry_.fallback_reason = reason;
                if (hwui_bridge_.bound()) {
                    hwui_bridge_.configure_renderer(kHwuiRendererCpu);
                }
            } else {
                const bool probe_ok = pending_probe.valid() ? pending_probe.get() : probe_gl();
                graphics_telemetry_.gles_major = probe.gles_major;
                graphics_telemetry_.gles_minor = probe.gles_minor;
                graphics_telemetry_.max_texture_size = probe.max_texture_size;
                graphics_telemetry_.egl_platform = probe.egl_platform;
                graphics_telemetry_.egl_vendor = probe.egl_vendor;
                graphics_telemetry_.gl_vendor = probe.gl_vendor;
                graphics_telemetry_.gl_renderer = probe.gl_renderer;
                graphics_telemetry_.gl_version = probe.gl_version;

                if (probe_ok && (renderer_mode_ == RendererMode::Gpu || probe.accelerated != 0)) {
                    hwui_bridge_.configure_renderer(kHwuiRendererGl);
                    graphics_telemetry_.selected = "gpu";
                    graphics_telemetry_.pipeline = "ganesh-gles";
                    graphics_telemetry_.accelerated = probe.accelerated != 0;
                } else if (renderer_mode_ == RendererMode::Gpu) {
                    std::string reason = probe.error[0] ? probe.error : "EGL/GLES 3.0 probe failed";
                    if (error) *error = "GPU renderer requested but failed to initialize: " + reason;
                    return false;
                } else {
                    graphics_telemetry_.fallback_reason =
                        probe_ok ? "GL renderer is software-only; using deterministic CPU in auto mode"
                                 : (probe.error[0] ? probe.error : "EGL/GLES 3.0 unavailable");
                    hwui_bridge_.configure_renderer(kHwuiRendererCpu);
                }
            }
        }

        gfx::HostSurfaceRegistry::instance().configure_buffer_layers(
            graphics_telemetry_.selected == "gpu", hwui_bridge_.raw_draw_hardware_buffer() != nullptr);
        artlet::startup::mark("renderer_configured");
        // Seed ro.system.product.cpu.abilist64 in shared libbase.so BEFORE HostRuntime JNI_OnLoad
        // so upstream property_initialize_ro_cpu_abilist() generates ro.product.cpu.abilist*
        // cleanly without needing any patch to HostRuntime.cpp.
#if !defined(__APPLE__)
        using SysPropSetFn = int (*)(const char*, const char*);
        if (auto sys_prop_set = reinterpret_cast<SysPropSetFn>(
                libandroid_runtime_.symbol("__system_property_set", nullptr))) {
            if (sys_prop_set("ro.system.product.cpu.abilist64", abi64.c_str()) == 0) {
                abilist_seeded_via_libbase = true;
            }
        }

#endif
        // The Darwin library has no HostRuntime property initializer. Seed the
        // final ABI keys via SystemProperties.set after JNI registration.
        using JniOnLoadFn = jint (*)(JavaVM*, void*);
        auto jni_on_load = reinterpret_cast<JniOnLoadFn>(libandroid_runtime_.symbol("JNI_OnLoad", &dl_err));
        if (!jni_on_load) {
            if (error) *error = "JNI_OnLoad not found in libandroid_runtime: " + dl_err;
            return false;
        }
        artlet::startup::mark("jni_begin");
        ScopedJniDumpHook jni_dump_hook(env);
        jint jni_ver = art::load_framework_paths(env, vm, jni_on_load);
        if (jni_ver == JNI_ERR || env->ExceptionCheck()) {
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }
            if (error) *error = "libandroid_runtime JNI_OnLoad failed";
            return false;
        }

        artlet::startup::mark("jni_end");
        jni_dump_hook.set_phase("artlet_host");
        using AnwFromSurfaceFn = void* (*)(JNIEnv*, jobject);
        using AnwReleaseFn = void (*)(void*);
        art::set_opengl_native_window_ops(
            reinterpret_cast<AnwFromSurfaceFn>(
                libandroid_runtime_.symbol("artlet_ANativeWindow_fromSurface", nullptr)),
            reinterpret_cast<AnwReleaseFn>(
                libandroid_runtime_.symbol("artlet_ANativeWindow_release", nullptr)));
        art::set_android_log_buf_write_fn(reinterpret_cast<art::AndroidLogBufWriteFn>(
            libandroid_runtime_.symbol("__android_log_buf_write", nullptr)));

        const bool register_hro_fallback =
            !manifest_.has_graphics_class("android.graphics.HardwareRendererObserver");
        if (!art::register_host_natives(env, &hwui_bridge_, register_hro_fallback, error) ||
            !art::register_virtual_files(env, webview_plugins_.string(), error)) {
            return false;
        }

        if (!seed_android_system_properties(env, manifest_, display_dpi_, abi64,
                                            abilist_seeded_via_libbase, data_dir_, error)) {
            return false;
        }

        // Initialize Android 17 ApplicationSharedMemory (memfd-backed process global state).
        const bool has_app_shm =
            std::find(manifest_.core_native_classes.begin(),
                      manifest_.core_native_classes.end(),
                      "com.android.internal.os.ApplicationSharedMemory") !=
            manifest_.core_native_classes.end();
        if (has_app_shm) {
            jclass asm_cls = env->FindClass("com/android/internal/os/ApplicationSharedMemory");
            if (asm_cls && !env->ExceptionCheck()) {
                jmethodID create_mid = env->GetStaticMethodID(
                    asm_cls, "create", "()Lcom/android/internal/os/ApplicationSharedMemory;");
                jmethodID set_mid = env->GetStaticMethodID(
                    asm_cls, "setInstance", "(Lcom/android/internal/os/ApplicationSharedMemory;)V");
                if (create_mid && set_mid && !env->ExceptionCheck()) {
                    jobject inst = env->CallStaticObjectMethod(asm_cls, create_mid);
                    if (inst && !env->ExceptionCheck()) {
                        env->CallStaticVoidMethod(asm_cls, set_mid, inst);
                        env->DeleteLocalRef(inst);
                    }
                }
            }
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
                if (error) *error = "failed to initialize ApplicationSharedMemory";
                return false;
            }
        }

        artlet::startup::mark("host_registered");
        // Initialize system font map when Typeface JNI and packaged fonts are available.
        const bool has_typeface =
            std::find(manifest_.graphics_native_classes.begin(),
                      manifest_.graphics_native_classes.end(),
                      "android.graphics.Typeface") != manifest_.graphics_native_classes.end();
        if (has_typeface && !manifest_.fonts_dir.empty() &&
            std::filesystem::exists(manifest_.fonts_dir / "font_fallback.xml")) {
            jclass typeface_cls = env->FindClass("android/graphics/Typeface");
            if (typeface_cls && !env->ExceptionCheck()) {
                jmethodID load_map_mid = env->GetStaticMethodID(
                    typeface_cls, "loadPreinstalledSystemFontMap", "()V");
                if (load_map_mid && !env->ExceptionCheck()) {
                    env->CallStaticVoidMethod(typeface_cls, load_map_mid);
                }
                if (!env->ExceptionCheck()) {
                    jmethodID load_native_mid = env->GetStaticMethodID(
                        typeface_cls, "loadNativeSystemFonts", "()V");
                    if (load_native_mid && !env->ExceptionCheck()) {
                        env->CallStaticVoidMethod(typeface_cls, load_native_mid);
                    }
                }
                if (env->ExceptionCheck()) {
                    env->ExceptionDescribe();
                    env->ExceptionClear();
                    if (error) *error = "failed to initialize Android Typeface system font map";
                    return false;
                }
            } else if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
                if (error) *error = "failed to load android.graphics.Typeface";
                return false;
            }
        }
    }

    artlet::startup::mark("runtime_ready");
    *out_vm = owner.release();
    *out_env = env;
    return true;
}

}  // namespace artlet::runtime
