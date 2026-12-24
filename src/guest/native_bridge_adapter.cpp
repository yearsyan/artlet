#include <jni.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include "platform/startup_trace.hpp"
#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/compatibility.hpp"
#include "guest/libdl.hpp"
#include "guest/native_bridge_handles.hpp"
#include "guest/ndk/android_activity.hpp"
#include "runtime/host_network.hpp"
#include "guest/ndk/ndk_apis.hpp"
#include "guest/shell_hooks.hpp"
#include "audio/pcm.hpp"
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#if defined(__APPLE__)
#include "guest/rewriter/loader.hpp"
#include "guest/rewriter/jni.hpp"
#include "guest/rewriter/rewriter.hpp"
using Loader = artlet::guest::a64::Loader;
constexpr auto kBridgeIsa = "arm64";
#else
#include "guest/guest_loader.hpp"
#if ARTLET_ENABLE_ARM64_TRANSLATION
#include "guest/translate/aarch64_elf_loader.hpp"
#include "guest/translate/host_closure.hpp"
#include "guest/translate/jni_bridge.hpp"
#include "guest/elf/apk_elf_source.hpp"
#endif
using Loader = artlet::guest::GuestLoader;
constexpr auto kBridgeIsa = "x86_64";
#endif

// Standalone C ABI definition matching AOSP 17
// art/libnativebridge/include/nativebridge/native_bridge.h (NativeBridgeCallbacks v9).
// Compiled into libartlet_nb.so and loaded by Host ART via:
//   -XX:NativeBridge=libartlet_nb.so -Xforce-nb-testing

extern "C" {

enum ArtletJNICallType {
    kArtletJNICallTypeRegular = 1,
    kArtletJNICallTypeCriticalNative = 2,
};

struct NativeBridgeRuntimeCallbacks;
struct NativeBridgeRuntimeValues;
struct native_bridge_namespace_t;

typedef bool (*NativeBridgeSignalHandlerFn)(int, siginfo_t*, void*);

struct NativeBridgeCallbacksV9 {
    uint32_t version;
    bool (*initialize)(const struct NativeBridgeRuntimeCallbacks* runtime_cbs,
                       const char* private_dir,
                       const char* instruction_set);
    void* (*loadLibrary)(const char* libpath, int flag);
    void* (*getTrampoline)(void* handle, const char* name, const char* shorty, uint32_t len);
    bool (*isSupported)(const char* libpath);
    const struct NativeBridgeRuntimeValues* (*getAppEnv)(const char* instruction_set);
    bool (*isCompatibleWith)(uint32_t bridge_version);
    NativeBridgeSignalHandlerFn (*getSignalHandler)(int signal);
    int (*unloadLibrary)(void* handle);
    const char* (*getError)();
    bool (*isPathSupported)(const char* library_path);
    bool (*unused_initAnonymousNamespace)(const char*, const char*);
    struct native_bridge_namespace_t* (*createNamespace)(
        const char* name,
        const char* ld_library_path,
        const char* default_library_path,
        uint64_t type,
        const char* permitted_when_isolated_path,
        struct native_bridge_namespace_t* parent_ns);
    bool (*linkNamespaces)(struct native_bridge_namespace_t* from,
                           struct native_bridge_namespace_t* to,
                           const char* shared_libs_sonames);
    void* (*loadLibraryExt)(const char* libpath, int flag, struct native_bridge_namespace_t* ns);
    struct native_bridge_namespace_t* (*getVendorNamespace)();
    struct native_bridge_namespace_t* (*getExportedNamespace)(const char* name);
    void (*preZygoteFork)();
    void* (*getTrampolineWithJNICallType)(void* handle,
                                          const char* name,
                                          const char* shorty,
                                          uint32_t len,
                                          enum ArtletJNICallType jni_call_type);
    void* (*getTrampolineForFunctionPointer)(const void* method,
                                             const char* shorty,
                                             uint32_t len,
                                             enum ArtletJNICallType jni_call_type);
    bool (*isNativeBridgeFunctionPointer)(const void* method);
    void* (*getTrampolineGeneric)(void* handle, const char* name, const char* signature);
};

}  // extern "C"

// Verify exact pointer-table size on 64-bit LP64 (8 bytes for uint32_t + padding + 21 pointers = 176 bytes).
static_assert(sizeof(NativeBridgeCallbacksV9) == 8 + 21 * sizeof(void*));

namespace {

std::atomic<bool> g_nb_initialized{false};

thread_local std::string bridge_error;

// ART can perform lookups during shutdown. Keep the registry and its module
// identities alive as long as the pinned NativeBridge image.
artlet::guest::NativeBridgeHandles& handles() {
    static auto* registry = new artlet::guest::NativeBridgeHandles;
    return *registry;
}

bool owns_art_handle(void* handle) {
    return handles().owns(handle);
}

bool nb_initialize(const struct NativeBridgeRuntimeCallbacks* /*runtime_cbs*/,
                   const char* /*private_dir*/,
                   const char* instruction_set) {
    // Accept nullptr private_dir (happens when CWD is read-only under PreInitializeNativeBridge(".")).
    if (instruction_set && std::strcmp(instruction_set, kBridgeIsa) != 0) {
        std::fprintf(stderr, "[Artlet][NativeBridge] Warning: unexpected ISA '%s'\n",
                     instruction_set);
    }
    g_nb_initialized.store(true, std::memory_order_release);
    return true;
}

#if ARTLET_ENABLE_ARM64_TRANSLATION
using namespace artlet::guest::translate;
bool translated = false;

void* translated_method(uintptr_t pc, const char* shorty, uint32_t len, bool critical) {
    if (!pc || !shorty || !*shorty) return nullptr;
    return HostClosurePool::instance().get_or_create(
        pc, critical ? HostClosureKind::JniCritical : HostClosureKind::JniRegular,
        len ? std::string(shorty, len) : std::string(shorty));
}

void* translated_symbol(const std::shared_ptr<artlet::guest::GuestModule>& mod, const char* name,
                        const char* shorty, uint32_t len, bool critical) {
    auto& loader = AArch64ElfLoader::instance();
    auto pc = loader.lookup_for_art(*mod, name);
    if (!pc) return nullptr;
    if (!std::strcmp(name, "JNI_OnLoad"))
        return HostClosurePool::instance().get_or_create(pc, HostClosureKind::JniOnLoad, "");
    if (!std::strcmp(name, "JNI_OnUnload"))
        return HostClosurePool::instance().get_or_create(pc, HostClosureKind::JniOnUnload, "");
    return translated_method(pc, shorty, len, critical);
}
#endif

void* load_library_impl(const char* libpath, int flag, uintptr_t ns = 0) {
    // ART calls JNI_OnLoad separately after this function returns.
    artlet::startup::Span trace("guest_load_begin", "guest_load_end");
    bridge_error.clear();
    std::shared_ptr<artlet::guest::GuestModule> module;
#if ARTLET_ENABLE_ARM64_TRANSLATION
    if (translated && libpath) {
        auto& loader = AArch64ElfLoader::instance();
        std::string path(libpath);
        const bool global = (flag & RTLD_GLOBAL) != 0;
        if (!ns) {
            if (auto slash = path.rfind('/'); slash != path.npos)
                loader.add_search_path(path.substr(0, slash));
            module = loader.load_library(path, &bridge_error, global);
        } else {
            artlet::guest::dl::State::Guard use(loader.linker_state());
            artlet::guest::dl::Request req;
            req.ns = ns;
            module = loader.load_library(path, &bridge_error, global, &req);
            if (module) loader.linker_state().pin(*module, global);
        }
        if (!module)
            std::fprintf(stderr, "[Artlet][Dynarmic] %s: %s\n", libpath, bridge_error.c_str());
    } else
#endif
    {
        module = Loader::instance().load_for_art(libpath, flag, ns);
    }
    if (!module) return nullptr;
    auto* handle = handles().open(module);
    if (!handle) bridge_error = "NativeBridge reference count overflow";
    return handle;
}

void* nb_load_library(const char* libpath, int flag) {
    void* handle = load_library_impl(libpath, flag);
    if (artlet::guest::compat::enabled.load(std::memory_order_relaxed)) {
        const int saved = errno;
        artlet::guest::compat::record(std::string(handle ? "HANDLED " : "ERROR ") +
                "NativeBridge.loadLibrary#" + artlet::guest::compat::module(libpath ? libpath : ""));
        errno = saved;
    }
    return handle;
}

// "count tier api" rows, with "-" for overflow for that tier. Keys contain
// identifiers only, with neither arguments nor host paths.
jobjectArray compatibility_snapshot(JNIEnv* env, jclass) {
    auto snapshot = artlet::guest::compat::snapshot();
    auto type = env->FindClass("java/lang/String");
    if (!type) return nullptr;
    auto array = env->NewObjectArray(static_cast<jsize>(snapshot.events.size() + snapshot.overflowByTier.size()), type, nullptr);
    env->DeleteLocalRef(type);
    if (!array) return nullptr;
    jsize index = 0;
    auto append = [&](const std::string& value) {
        auto text = env->NewStringUTF(value.c_str());
        if (!text) return false;
        env->SetObjectArrayElement(array, index++, text);
        env->DeleteLocalRef(text);
        return !env->ExceptionCheck();
    };
    for (const auto& [tier, count] : snapshot.overflowByTier) {
        if (!append(std::to_string(count) + " " + tier + " -")) return nullptr;
    }
    for (const auto& [key, count] : snapshot.events) {
        if (!append(std::to_string(count) + " " + key)) return nullptr;
    }
    return array;
}

void* lookup_trampoline(void* handle, const char* name, const char* shorty,
                        [[maybe_unused]] uint32_t len, [[maybe_unused]] bool critical) {
    if (!name) return nullptr;
    auto module = handles().lookup(handle);
    if (!module) return nullptr;
#if ARTLET_ENABLE_ARM64_TRANSLATION
    if (translated) return translated_symbol(module, name, shorty, len, critical);
#endif
#if defined(__APPLE__)
    return Loader::instance().lookup_for_art(*module, name, shorty, critical);
#else
    (void)shorty;
    return Loader::instance().lookup_for_art(*module, name);
#endif
}

void* nb_get_trampoline(void* handle, const char* name, const char* shorty, uint32_t len) {
    return lookup_trampoline(handle, name, shorty, len, false);
}

bool nb_is_supported(const char* libpath) {
#if ARTLET_ENABLE_ARM64_TRANSLATION
    if (translated) return libpath && artlet::guest::elf::probe_elf_supported(
        libpath, artlet::guest::elf::kEmAArch64);
#endif
    return Loader::instance().is_supported_path(libpath);
}

const struct NativeBridgeRuntimeValues* nb_get_app_env(const char* /*instruction_set*/) {
    return nullptr;
}

bool nb_is_compatible_with(uint32_t bridge_version) {
    return bridge_version >= 1 && bridge_version <= 9;
}

NativeBridgeSignalHandlerFn nb_get_signal_handler(int /*signal*/) {
    // Preserve ART's own SIGSEGV handler unmodified.
    return nullptr;
}

int nb_unload_library(void* handle) {
    bridge_error.clear();
    if (handles().close(handle)) return 0;
    bridge_error = "Unknown or closed NativeBridge handle";
    return -1;
}

const char* nb_get_error() {
    return bridge_error.empty() ? Loader::instance().peek_last_error() : bridge_error.c_str();
}

bool nb_is_path_supported(const char* library_path) {
    return library_path != nullptr && library_path[0] != '\0';
}

namespace ns_api = artlet::guest::dl;

bool nb_unused_init_anonymous_namespace(const char* sonames, const char* paths) {
    return ns_api::init_anonymous_namespace(sonames, paths);
}

native_bridge_namespace_t* nb_create_namespace(const char* name, const char* path, const char* dirs,
                                                uint64_t type, const char* permitted,
                                                native_bridge_namespace_t* parent) {
    auto* result = ns_api::create_namespace(name, path, dirs, type, permitted, parent);
    return static_cast<native_bridge_namespace_t*>(result);
}

bool nb_link_namespaces(native_bridge_namespace_t* from, native_bridge_namespace_t* to,
                        const char* sonames) {
    return ns_api::link_namespaces(from, to, sonames);
}

void* nb_load_library_ext(const char* libpath, int flag, native_bridge_namespace_t* handle) {
    if (!handle) return nb_load_library(libpath, flag);
    uintptr_t ns;
    if (!ns_api::namespace_id(handle, &ns)) {
        bridge_error = "Invalid NativeBridge namespace";
        return nullptr;
    }
    return load_library_impl(libpath, flag, ns);
}

native_bridge_namespace_t* nb_get_vendor_namespace() {
    return static_cast<native_bridge_namespace_t*>(ns_api::exported_namespace("vendor"));
}

native_bridge_namespace_t* nb_get_exported_namespace(const char* name) {
    return static_cast<native_bridge_namespace_t*>(ns_api::exported_namespace(name));
}

void nb_pre_zygote_fork() {}

void* nb_get_trampoline_with_jni_call_type(void* handle,
                                           const char* name,
                                           const char* shorty,
                                           uint32_t len,
                                           enum ArtletJNICallType type) {
    return lookup_trampoline(handle, name, shorty, len, type == kArtletJNICallTypeCriticalNative);
}

void* nb_get_trampoline_for_function_pointer(const void* method,
                                             const char* shorty,
                                             uint32_t len,
                                             enum ArtletJNICallType type) {
#if defined(__APPLE__)
    (void)len;
    return Loader::instance().trampoline_for_pointer(
        method, shorty, type == kArtletJNICallTypeCriticalNative);
#else
    (void)type;
    (void)shorty;
    (void)len;
#if ARTLET_ENABLE_ARM64_TRANSLATION
    if (translated && AArch64ElfLoader::instance().contains_address(method))
        return translated_method(reinterpret_cast<uintptr_t>(method), shorty, len,
                                 type == kArtletJNICallTypeCriticalNative);
#endif
    // Same ISA (x86_64) and SysV calling convention on Linux Host.
    return const_cast<void*>(method);
#endif
}

bool nb_is_native_bridge_function_pointer(const void* method) {
#if ARTLET_ENABLE_ARM64_TRANSLATION
    if (translated) return AArch64ElfLoader::instance().contains_address(method);
#endif
    return Loader::instance().contains_address(method);
}

void* nb_get_trampoline_generic(void* handle, const char* name, const char* /*signature*/) {
    return nb_get_trampoline(handle, name, nullptr, 0);
}

}  // namespace

// Mandatory data symbol looked up via dlsym("NativeBridgeItf") by AOSP libnativebridge.so.
extern "C" __attribute__((visibility("default"))) NativeBridgeCallbacksV9 NativeBridgeItf = {
    /* version */ 9,
    /* initialize */ nb_initialize,
    /* loadLibrary */ nb_load_library,
    /* getTrampoline */ nb_get_trampoline,
    /* isSupported */ nb_is_supported,
    /* getAppEnv */ nb_get_app_env,
    /* isCompatibleWith */ nb_is_compatible_with,
    /* getSignalHandler */ nb_get_signal_handler,
    /* unloadLibrary */ nb_unload_library,
    /* getError */ nb_get_error,
    /* isPathSupported */ nb_is_path_supported,
    /* unused_initAnonymousNamespace */ nb_unused_init_anonymous_namespace,
    /* createNamespace */ nb_create_namespace,
    /* linkNamespaces */ nb_link_namespaces,
    /* loadLibraryExt */ nb_load_library_ext,
    /* getVendorNamespace */ nb_get_vendor_namespace,
    /* getExportedNamespace */ nb_get_exported_namespace,
    /* preZygoteFork */ nb_pre_zygote_fork,
    /* getTrampolineWithJNICallType */ nb_get_trampoline_with_jni_call_type,
    /* getTrampolineForFunctionPointer */ nb_get_trampoline_for_function_pointer,
    /* isNativeBridgeFunctionPointer */ nb_is_native_bridge_function_pointer,
    /* getTrampolineGeneric */ nb_get_trampoline_generic,
};

namespace artlet::guest { bool install_input_receivers(JNIEnv*); }

// Narrow C API called by ArtRuntimeBackend (art_vm.cpp) to configure and inspect GuestLoader.
extern "C" {

__attribute__((visibility("default"))) bool artlet_nb_register_compat(JNIEnv* env) {
    JavaVM* vm = nullptr;
    if (env && env->GetJavaVM(&vm) == JNI_OK && vm) {
        artlet::guest::configure_ndk_host_java_vm(vm);
    }
    auto cls = env->FindClass("dev/artlet/services/TelemetryLog");
    if (!cls) return false;
    JNINativeMethod method{const_cast<char*>("nativeSnapshot"), const_cast<char*>("()[Ljava/lang/String;"),
                           reinterpret_cast<void*>(compatibility_snapshot)};
    const bool ok = env->RegisterNatives(cls, &method, 1) == JNI_OK;
    env->DeleteLocalRef(cls);
    artlet::guest::compat::enabled.store(ok, std::memory_order_relaxed);
    return ok;
}

#if ARTLET_ENABLE_ARM64_TRANSLATION
__attribute__((visibility("default"))) bool artlet_nb_prefers_arm64(const char* path) {
    return artlet::guest::elf::apk_prefers_arm64(path);
}
#endif

__attribute__((visibility("default"))) void artlet_nb_set_audio_factories(
        artlet::audio::Factory output, artlet::audio::InputFactory input) {
    artlet::audio::factory = output;
    artlet::audio::input_factory = input;
}

__attribute__((visibility("default"))) bool artlet_nb_register_activity(JNIEnv* env, artlet::audio::Factory output) {
    artlet::connectivity::initialize(env);
    if (!artlet::guest::install_input_receivers(env)) return false;
    artlet::audio::factory = output;
#if defined(__APPLE__)
    return artlet::guest::register_native_activity(env, {
        Loader::native_entry, Loader::call_native,
        [](JNIEnv* env, JavaVM* vm, void** e, void** v) {
            artlet::guest::a64::Jni::wrap(env, vm, e, v);
        }
    });
#else
#if ARTLET_ENABLE_ARM64_TRANSLATION
    if (translated) return artlet::guest::register_native_activity(env, {
        [](const char* path, const char* symbol, std::string& error) -> uintptr_t {
            auto& loader = AArch64ElfLoader::instance();
            auto mod = loader.load_library(path, &error);
            return mod ? loader.lookup_symbol(mod, symbol) : 0;
        },
        [](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c, std::string&) {
            return GuestThreadContext::current().invoke_u64(pc, a, b, c);
        },
        [](JNIEnv* env, JavaVM* vm, void** e, void** v) {
            auto& jni = JniArm64Bridge::instance();
            *e = jni.wrap_host_env(env);
            *v = jni.wrap_host_vm(vm);
        }
    });
#endif
    return artlet::guest::register_native_activity(env, {
        [](const char* path, const char* symbol, std::string& error) -> uintptr_t {
            auto& loader = Loader::instance();
            auto module = loader.load_for_art(path, RTLD_NOW | RTLD_LOCAL);
            if (!module) {
                if (auto* why = loader.peek_last_error()) error = why;
                return 0;
            }
            return reinterpret_cast<uintptr_t>(loader.lookup_for_art(*module, symbol));
        },
        nullptr,  // Same-ISA callbacks use their own parameter and return types.
        [](JNIEnv* env, JavaVM* vm, void** e, void** v) { *e = env; *v = vm; }
    });
#endif
}

// A distinct config symbol prevents a legacy CLI from enabling this adapter
// without installing the handle check in Host ART first.
using HandleCheck = bool (*)(void*);
__attribute__((visibility("default"))) HandleCheck artlet_nb_configure_opaque(
    uint32_t logical_uid, uint32_t android_api_level,
    const char* runtime_pack_lib64, const char* initial_search_path) {
    artlet::guest::GuestLoaderConfig cfg;
    cfg.logical_uid = logical_uid >= 10000 ? logical_uid : 10000;
    cfg.android_api_level = android_api_level > 0 ? android_api_level : 37;
    if (runtime_pack_lib64) cfg.runtime_pack_lib64 = runtime_pack_lib64;
    artlet::guest::diagnostics::configure_timezones(runtime_pack_lib64);
    if (initial_search_path && initial_search_path[0] != '\0') {
        cfg.search_paths.emplace_back(initial_search_path);
    }
    Loader::instance().configure(cfg);
#if ARTLET_ENABLE_ARM64_TRANSLATION
    translated = initial_search_path && std::string_view(initial_search_path).ends_with("!/lib/arm64-v8a");
    if (translated) AArch64ElfLoader::instance().add_search_path(initial_search_path);
#endif
    return owns_art_handle;
}

__attribute__((visibility("default"))) void artlet_nb_set_shell_hooks(
    artlet::guest::GuestShellPopenFn popen_fn,
    artlet::guest::GuestShellPcloseFn pclose_fn,
    artlet::guest::GuestShellSystemFn system_fn) {
    artlet::guest::set_shell_hooks(popen_fn, pclose_fn, system_fn);
}

#if defined(__APPLE__) && defined(__aarch64__)
__attribute__((visibility("default"))) void artlet_nb_set_art_sigchain_add(void* fn) {
    artlet::guest::a64::Rewriter::set_art_sigchain_add(fn);
}
#endif

__attribute__((visibility("default"))) void artlet_nb_shutdown_presenters() {
    artlet::guest::vk::shutdown_presenters();
}

__attribute__((visibility("default"))) bool artlet_nb_is_initialized() {
    return g_nb_initialized.load(std::memory_order_acquire);
}

__attribute__((visibility("default"))) size_t artlet_nb_get_telemetry_json(char* buf, size_t cap) {
    std::string j =
#if ARTLET_ENABLE_ARM64_TRANSLATION
        translated ? AArch64ElfLoader::instance().telemetry_json() :
#endif
        Loader::instance().telemetry_json();
    if (!buf || cap == 0) return j.size();
    size_t n = j.size() < cap - 1 ? j.size() : cap - 1;
    std::memcpy(buf, j.data(), n);
    buf[n] = '\0';
    return j.size();
}

__attribute__((visibility("default"))) size_t artlet_nb_symbolize_pc(uintptr_t pc,
                                                                       char* buf,
                                                                       size_t cap) {
    std::string s = Loader::instance().format_symbolized_pc(pc);
    if (!buf || cap == 0) return s.size();
    size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    std::memcpy(buf, s.data(), n);
    buf[n] = '\0';
    return s.size();
}

}  // extern "C"
