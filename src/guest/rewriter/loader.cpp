#include "guest/compatibility.hpp"
#include "guest/libdl.hpp"
#include "guest/translate/aapcs64.hpp"
#include "guest/proc_maps.hpp"
#include "guest/abi/arm64_atexit.hpp"
#include "guest/abi/guest_tls.hpp"
#include "guest/rewriter/loader.hpp"
#include "platform/startup_trace.hpp"

#include "guest/elf/aarch64_image.hpp"
#include "guest/elf/apk_elf_source.hpp"
#include "guest/rewriter/jni.hpp"
#include "guest/rewriter/imports.hpp"
#include "guest/rewriter/platform.hpp"
#include "guest/ndk/ndk_apis.hpp"
#include "graphics/host_gles_dispatch.hpp"
#include "platform/system_properties.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>

namespace artlet::guest::a64 {
namespace {
namespace fs = std::filesystem;
using Module = std::shared_ptr<GuestModule>;
thread_local std::string last_error;

bool platform_library(std::string_view name) {
    constexpr std::string_view libraries[] = {
        "libc.so", "libstdc++.so", "libz.so", "libm.so", "libdl.so", "libdl_android.so", "liblog.so", "libandroid.so",
        "libEGL.so", "libGLESv2.so", "libGLESv3.so", "libOpenSLES.so", "libaaudio.so", "libjnigraphics.so",
        "libnativewindow.so", "libsync.so", "libnativehelper.so", "libicu.so",
        "libmediandk.so", "libvulkan.so",
    };
    return std::find(std::begin(libraries), std::end(libraries), name) != std::end(libraries);
}

struct Runtime {
    std::recursive_mutex mu;
    Rewriter engine;
    Arm64AtExit destructors;
    Jni jni{engine};
    GuestLoaderConfig config;
    Imports imports;
    std::vector<Module> modules;
    dl::State linker;
    uintptr_t tlsdesc_token = 0;

    Runtime();
    void unload();
    std::string path(const char* spec) const;
    Module load(const std::string& spec, std::string& error, dl::Request* options = nullptr,
                const std::string& caller_dir = {});
    Module map_image(const std::string& spec, const std::string& caller_dir, dl::Request& req,
                     dl::Modules& created, dl::Modules& order, std::string& error);
    bool relocate(GuestModule& mod, std::string& error);
    bool resolve_ifunc(uintptr_t resolver, uint64_t& target, std::string& error);
};

// ART may retain trampoline addresses until process exit, including after
// dlclose. Pin their bindings, translations and source mappings together.
Runtime& runtime() {
    static auto* rt = new Runtime;
    return *rt;
}

thread_local std::string dl_error;
thread_local std::string dl_message;

bool open_module(Registers& r, bool extended) {
    auto& rt = runtime();
    dl::State::Guard use(rt.linker);
    std::lock_guard lock(rt.mu);
    const auto* name = reinterpret_cast<const char*>(r.x[0]);
    if (std::getenv("ARTLET_TRACE_LINKER"))
        std::fprintf(stderr, "[dlopen] %s\n", name ? name : "<global>");
    dl::Request options;
    options.ns = rt.linker.caller_namespace(r.x[30]);
    auto* ext = extended ? reinterpret_cast<const dl::ExtInfo*>(r.x[2]) : nullptr;
    if (!options.prepare(name, int(r.x[1]), ext, elf::kEmAArch64, dl_error)) {
        r.x[0] = 0;
        return true;
    }
    if (!name) { r.x[0] = uintptr_t(rt.linker.acquire(1, {}, options.ns)); return true; }
    auto base = fs::path(name).filename().string();
    if (!options.from_fd() && platform_library(base)) {
        r.x[0] = uintptr_t(rt.linker.acquire(2, base));
        return true;
    }
    std::string spec = options.key(name);
    if (!options.from_fd() && spec.ends_with(".dylib")) spec.replace(spec.size() - 6, 6, ".so");
    std::string caller_dir;
    for (const auto& m : rt.modules) {
        if (options.ns == m->namespace_id && m->contains_address(r.x[30])) {
            caller_dir = m->container_dir;
            break;
        }
    }
    // ELF constructors can probe optional symbols. Their thread-local dlerror
    // must not be mistaken for an engine failure of this outer dlopen.
    std::string load_error;
    auto mod = rt.load(spec, load_error, &options, caller_dir);
    if (!mod) dl_error = std::move(load_error);
    if (!mod && std::getenv("ARTLET_TRACE_LINKER"))
        std::fprintf(stderr, "[dlopen] failed %s\n", dl_error.c_str());
    r.x[0] = mod ? uintptr_t(rt.linker.open(*mod, int(r.x[1]))) : 0;
    if (mod && !r.x[0]) dl_error = "RTLD_NOLOAD: module not loaded";
    return true;
}

bool lookup_symbol(Registers& r, bool versioned) {
    auto& rt = runtime();
    dl::State::Guard use(rt.linker);
    std::lock_guard lock(rt.mu);
    dl::Handle handle;
    const bool next = r.x[0] == UINTPTR_MAX;  // LP64 RTLD_NEXT
    bool valid = next || rt.linker.resolve(reinterpret_cast<void*>(r.x[0]), handle);
    if (!handle.target) handle.ns = rt.linker.caller_namespace(r.x[30]);
    const char* name = reinterpret_cast<const char*>(r.x[1]);
    const char* version = versioned ? reinterpret_cast<const char*>(r.x[2]) : nullptr;
    r.x[0] = 0;
    if (!valid || !name || !*name) {
        dl_error = valid ? "empty guest symbol" : "invalid or closed dlopen handle";
        return true;
    }
    dl::Modules scope;
    if (handle.target <= 1) {
        scope = rt.linker.default_scope(rt.modules, handle.ns, handle.target ? 0 : r.x[30], next);
    } else if (handle.target > 2) {
        for (const auto& mod : rt.modules)
            if (uintptr_t(mod.get()) == handle.target && dl::enumerable(*mod)) scope.push_back(mod);
    }
    for (size_t i = 0; i < scope.size(); ++i) {
        auto mod = scope[i];
        if (handle.target > 2) {
            for (const auto& dep : mod->dependencies)
                if (std::find(scope.begin(), scope.end(), dep) == scope.end()) scope.push_back(dep);
        }
        auto sym = mod->lookup_defined_symbol(name, version, true);
        if (sym.found) {
            if (sym.sym_type == elf::kSttGnuIfunc) {
                if (!rt.resolve_ifunc(sym.address, r.x[0], dl_error)) r.x[0] = 0;
            } else if (sym.sym_type == elf::kSttTls) {
                r.x[0] = mod->tls_module_id
                    ? reinterpret_cast<uintptr_t>(
                          GuestTlsRegistry::instance().get_tls_addr(mod->tls_module_id, sym.raw_value))
                    : 0;
            } else {
                r.x[0] = sym.address;
            }
            return true;
        }
    }
    if (dl::matches_version(handle.library, name, version, true)) {
        if ((r.x[0] = resolve_graphics(rt.engine, name))) return true;
        auto it = rt.imports.find(name);
        if (it != rt.imports.end()) { r.x[0] = it->second; return true; }
    }
    compat::missing_symbol(name, version != nullptr);
    if (std::getenv("ARTLET_TRACE_LINKER")) std::fprintf(stderr, "[dlsym] unavailable %s\n", name);
    dl_error = std::string("missing guest symbol ") + name;
    return true;
}

bool address_info(Registers& r, std::string&) {
    r.x[0] = Loader::dladdr_guest(reinterpret_cast<const void*>(r.x[0]),
                                   reinterpret_cast<Dl_info*>(r.x[1]));
    return true;
}

bool iterate_headers(Registers& r, std::string& error) {
    struct PhdrInfo {
        uintptr_t addr;
        const char* name;
        const elf::Elf64Phdr* phdr;
        uint16_t phnum;
        uint16_t pad[3];
        uint64_t adds;
        uint64_t subs;
        size_t tls_modid;
        void* tls_data;
    };
    auto& rt = runtime();
    dl::State::Guard use(rt.linker);
    std::vector<Module> snapshot;
    {
        std::lock_guard lock(rt.mu);
        for (const auto& mod : rt.modules)
            if (dl::enumerable(*mod) && rt.linker.visible(*mod)) snapshot.push_back(mod);
    }
    auto cb = r.x[0];
    r.x[0] = 0;
    if (!cb) return true;
    const auto [adds, subs] = rt.linker.counts();
    for (const auto& m : snapshot) {
        PhdrInfo info{
            m->load_bias,
            m->guest_path.c_str(),
            m->mapped_phdrs ? m->mapped_phdrs : m->phdrs.data(),
            m->phnum,
            {},
            adds,
            subs,
            static_cast<size_t>(m->tls_module_id),
            m->tls_module_id ? GuestTlsRegistry::instance().peek_tls_block(m->tls_module_id) : nullptr,
        };
        Arguments args;
        args.x[0] = reinterpret_cast<uintptr_t>(&info);
        args.x[1] = sizeof(info);
        args.x[2] = r.x[1];
        Result result{};
        if (!rt.engine.invoke(cb, args, &result, error)) return false;
        r.x[0] = result.x0;
        if (int(r.x[0])) break;
    }
    return true;
}

Runtime::Runtime() {
    linker.set_reclaimer([this] { unload(); });
    add_bionic_imports(engine, imports);
    install_platform(engine, imports);
    install_threads(engine, imports);
    install_io(engine, imports);
    install_net(engine, imports);
    tlsdesc_token = engine.add_import([](Registers& r, std::string&) {
        const auto* slot = reinterpret_cast<const uint64_t*>(r.x[0]);
        const auto* arg = reinterpret_cast<const GuestTlsDescArg*>(slot[1]);
        void* addr = arg ? GuestTlsRegistry::instance().get_tls_addr(arg->module_id, arg->offset)
                         : nullptr;
        r.x[0] = addr ? (reinterpret_cast<uintptr_t>(addr) - Rewriter::thread_pointer()) : 0;
        return true;
    });
    auto bind = [&](const char* name, Import fn) { imports.emplace(name, engine.add_import(fn)); };
    bind("android_get_device_api_level", [](Registers& r, std::string&) {
        r.x[0] = runtime().config.android_api_level;
        return true;
    });
    bind("__tls_get_addr", [](Registers& r, std::string&) {
        const auto* idx = reinterpret_cast<const GuestTlsIndex*>(r.x[0]);
        r.x[0] = idx ? reinterpret_cast<uintptr_t>(
                           GuestTlsRegistry::instance().get_tls_addr(idx->ti_module, idx->ti_offset))
                     : 0;
        return true;
    });
    bind("__cxa_thread_atexit_impl", [](Registers& r, std::string&) {
        r.x[0] = GuestTlsRegistry::instance().register_thread_atexit(
            r.x[0], r.x[1], r.x[2], [](uintptr_t pc, uintptr_t obj) {
                std::string error;
                Loader::call_native(pc, obj, 0, 0, error);
                if (!error.empty())
                    std::fprintf(stderr, "[Artlet][Rewriter] thread_atexit dtor failed: %s\n",
                                 error.c_str());
            });
        return true;
    });
    bind("dlopen", [](Registers& r, std::string&) { return open_module(r, false); });
    bind("android_dlopen_ext", [](Registers& r, std::string&) { return open_module(r, true); });
    bind("android_create_namespace", [this](Registers& r, std::string&) {
        auto str = [&](int i) { return reinterpret_cast<const char*>(r.x[i]); };
        r.x[0] = uintptr_t(dl::create_namespace(str(0), str(1), str(2), r.x[3], str(4),
            reinterpret_cast<void*>(r.x[5]), linker.caller_namespace(r.x[30])));
        return true;
    });
    bind("android_link_namespaces", [](Registers& r, std::string&) {
        r.x[0] = dl::link_namespaces(reinterpret_cast<void*>(r.x[0]), reinterpret_cast<void*>(r.x[1]),
                                     reinterpret_cast<const char*>(r.x[2]));
        return true;
    });
    bind("android_get_exported_namespace", [](Registers& r, std::string&) {
        r.x[0] = uintptr_t(dl::exported_namespace(reinterpret_cast<const char*>(r.x[0])));
        return true;
    });
    bind("android_init_anonymous_namespace", [](Registers& r, std::string&) {
        r.x[0] = dl::init_anonymous_namespace(reinterpret_cast<const char*>(r.x[0]),
                                             reinterpret_cast<const char*>(r.x[1]));
        return true;
    });
    bind("dlsym", [](Registers& r, std::string&) { return lookup_symbol(r, false); });
    bind("dlvsym", [](Registers& r, std::string&) { return lookup_symbol(r, true); });
    bind("__cfi_shadow_size", [this](Registers& r, std::string&) {
        r.x[0] = linker.shadow_size();
        return true;
    });
    auto cfi = [this](Registers& r, std::string& error, bool diagnostic) {
        auto target = r.x[1];
        if (engine.is_import(target)) return true;
        auto check = linker.check_for(translate::strip_a64_tbi(target));
        if (!check) return true;
        Arguments args{{r.x[0], target, diagnostic ? r.x[2] : 0}};
        return engine.invoke(check, args, nullptr, error);
    };
    bind("__cfi_slowpath", [cfi](Registers& r, std::string& error) { return cfi(r, error, false); });
    bind("__cfi_slowpath_diag", [cfi](Registers& r, std::string& error) { return cfi(r, error, true); });
    bind("dladdr", address_info);
    bind("dl_iterate_phdr", iterate_headers);
    bind("dlclose", [](Registers& r, std::string&) {
        auto& rt = runtime();
        if (rt.linker.close(reinterpret_cast<void*>(r.x[0]), r.x[30])) { r.x[0] = 0; return true; }
        dl_error = "invalid or closed dlopen handle"; r.x[0] = UINT64_MAX; return true;
    });
    bind("dlerror", [](Registers& r, std::string&) {
        dl_message = std::exchange(dl_error, {});
        r.x[0] = dl_message.empty() ? 0 : reinterpret_cast<uintptr_t>(dl_message.c_str());
        return true;
    });
    bind("__system_property_get", [](Registers& r, std::string&) {
        const char* key_c = reinterpret_cast<const char*>(r.x[0]);
        char* out = reinterpret_cast<char*>(r.x[1]);
        if (!key_c || !out) { r.x[0] = 0; return true; }
        if (int n = artlet::platform::get_system_property(key_c, out); n > 0) {
            r.x[0] = static_cast<uint64_t>(n);
            return true;
        }
        auto key = std::string_view(key_c);
        std::string value;
        if (key == "ro.build.version.sdk") {
            value = std::to_string(runtime().config.android_api_level);
        } else if (key == "ro.product.cpu.abi") {
            value = "arm64-v8a";
        }
        std::memcpy(out, value.c_str(), value.size() + 1);
        r.x[0] = value.size();
        return true;
    });
    bind("getpid", [](Registers& r, std::string&) { r.x[0] = getpid(); return true; });
    for (auto name : {"getuid", "geteuid", "getgid", "getegid"})
        bind(name, [](Registers& r, std::string&) { r.x[0] = runtime().config.logical_uid; return true; });
    auto getres_fn = [](Registers& r, std::string&) {
        const uint32_t u = static_cast<uint32_t>(runtime().config.logical_uid);
        if (auto* p = reinterpret_cast<uint32_t*>(r.x[0])) *p = u;
        if (auto* p = reinterpret_cast<uint32_t*>(r.x[1])) *p = u;
        if (auto* p = reinterpret_cast<uint32_t*>(r.x[2])) *p = u;
        r.x[0] = 0;
        return true;
    };
    bind("getresuid", getres_fn);
    bind("getresgid", getres_fn);
    bind("strlen", [](Registers& r, std::string&) {
        r.x[0] = std::strlen(reinterpret_cast<const char*>(r.x[0])); return true;
    });
    bind("memcpy", [](Registers& r, std::string&) {
        std::memcpy(reinterpret_cast<void*>(r.x[0]), reinterpret_cast<const void*>(r.x[1]), r.x[2]);
        return true;
    });
    bind("memmove", [](Registers& r, std::string&) {
        std::memmove(reinterpret_cast<void*>(r.x[0]), reinterpret_cast<const void*>(r.x[1]), r.x[2]);
        return true;
    });
    bind("memset", [](Registers& r, std::string&) {
        std::memset(reinterpret_cast<void*>(r.x[0]), int(r.x[1]), r.x[2]); return true;
    });
    bind("__cxa_atexit", [this](Registers& r, std::string&) {
        r.x[0] = destructors.add(r.x[0], r.x[1], r.x[2]);
        return true;
    });
    bind("__cxa_finalize", [this](Registers& r, std::string& error) {
        return destructors.finalize(r.x[0], [&](uintptr_t pc, uintptr_t arg) {
            return engine.invoke(pc, Arguments{{arg}}, nullptr, error);
        });
    });
    // Guest fork is unavailable. Never register guest PCs with Darwin.
    bind("__register_atfork", [](Registers& r, std::string&) { r.x[0] = 0; return true; });
    bind("pthread_atfork", [](Registers& r, std::string&) { r.x[0] = 0; return true; });

}

void Runtime::unload() {
    dl::Modules retiring;
    {
        std::lock_guard lock(mu);
        retiring = linker.take_retired(modules);
    }
    for (auto& m : retiring) {
        std::string error;
        auto invoke = [&](uintptr_t pc, Arguments args) {
            if (!engine.invoke(pc, args, nullptr, error))
                std::fprintf(stderr, "[Artlet][Rewriter] %s finalizer failed: %s\n",
                             m->display_name().c_str(), error.c_str());
            // Drain all registrations, even after a failed invocation. A
            // pending destructor must never point into a recycled image.
            return true;
        };
        dl::run_fini(*m, [&](uintptr_t pc) { return invoke(pc, {}); });
        destructors.finalize_image(*m, [&](uintptr_t pc, uintptr_t arg) {
            return invoke(pc, Arguments{{arg}});
        });
    }
    for (auto& m : retiring) {
        unregister_image_mapping(engine, m->map_start, m->map_end);
        engine.remove_code(m->map_start, m->map_end);
        linker.forget(*m);
        dl::release_image(*m);
    }
}

std::string Runtime::path(const char* spec) const {
    if (!spec || !*spec) return {};
    std::string s(spec);
    if (s.ends_with(".dylib")) s.replace(s.size() - 6, 6, ".so");
    if (s.find('/') == s.npos) {
        for (const auto& dir : config.search_paths) {
            auto path = dir + "/" + s;
            if (elf::probe_elf_supported(path, elf::kEmAArch64)) return path;
        }
    }
    return s;
}

bool Runtime::relocate(GuestModule& mod, std::string& error) {
    const auto scope = linker.relocation_scope(mod, modules);
    auto resolve = [&](const char* name, const char* version, bool weak, elf::A64Symbol* out) {
        auto lookup = [&](const GuestModule& obj, bool local_only = false) {
            auto sym = obj.lookup_defined_symbol(name, version);
            if (!sym.found || (local_only && !sym.is_protected && !obj.has_symbolic)) return false;
            mod.record_provider(&obj);
            *out = {sym.address, sym.raw_value, sym.sym_type, &obj, true};
            return true;
        };
        if (lookup(mod, true)) return true;
        for (const auto* candidate : scope) if (lookup(*candidate)) return true;
        if (auto it = imports.find(name); it != imports.end()) {
            *out = {it->second, 0, elf::kSttFunc, nullptr, true};
            return true;
        }
        if (auto target = resolve_graphics(engine, name)) {
            *out = {target, 0, elf::kSttFunc, nullptr, true};
            return true;
        }
        if (weak) { *out = {}; return true; }
        // Defer missing function diagnostics to the first call. Data symbols
        // must always have a real address before constructors can run.
        if (out->sym_type == elf::kSttFunc) {
            auto target = engine.add_import([symbol = std::string(name), owner = mod.display_name()](
                    Registers& r, std::string& err) {
                artlet::guest::compat::missing_import(owner, symbol);
                err = "unimplemented Android import " + symbol;
                std::fprintf(stderr, "[Artlet][Rewriter] %s LR=%llx\n", err.c_str(), r.x[30]);
                return false;
            });
            *out = {target, 0, elf::kSttFunc, nullptr, true};
            return true;
        }
        artlet::guest::compat::missing_import(mod.display_name(), name);
        error = mod.display_name() + ": unresolved AArch64 import " + name;
        return false;
    };
    auto tls = [&](uint64_t* slot, uint64_t mod_id, uint64_t tls_off) {
        mod.tlsdesc_args.push_back(GuestTlsDescArg{mod_id, tls_off});
        slot[0] = tlsdesc_token;
        slot[1] = reinterpret_cast<uint64_t>(&mod.tlsdesc_args.back());
        return true;
    };
    return elf::relocate_a64(&mod, resolve, tls, &error);
}

bool Runtime::resolve_ifunc(uintptr_t resolver, uint64_t& target, std::string& error) {
    // Bionic's AArch64 resolver ABI passes HWCAP plus a size-tagged argument.
    struct Info { uint64_t size, hwcap, hwcap2; };
    Info info{sizeof(Info), guest_hwcap(), 0};
    Arguments args{};
    args.x[0] = info.hwcap | (uint64_t{1} << 62);
    args.x[1] = reinterpret_cast<uintptr_t>(&info);
    Result result{};
    if (!engine.invoke(resolver, args, &result, error)) return false;
    target = result.x0;
    return true;
}

Module Runtime::map_image(const std::string& spec, const std::string& caller_dir, dl::Request& req,
                          dl::Modules& created, dl::Modules& order, std::string& error) {
    std::string resolved;
    Module found;
    if (!dl::locate(req, spec, caller_dir, config.search_paths, modules, elf::kEmAArch64,
                    resolved, found, &error)) return {};
    if (found) return found;
    elf::ElfSourceBlob blob;
    if (!req.read(resolved, blob, &error, elf::kEmAArch64)) return {};
    if (auto m = dl::find_module(modules, req.ns, blob.canonical_id)) return m;
    auto mod = std::make_shared<GuestModule>();
    mod->namespace_id = req.ns;
    mod->canonical_id = blob.canonical_id;
    mod->container_dir = fs::path(resolved).parent_path().string();
    mod->source_kind = blob.source_kind;
    mod->source_path = blob.container_path;
    mod->source_offset = blob.data_offset;
    if (!elf::map_a64_image(blob, mod.get(), &error, req.plan.get()) ||
        !elf::parse_a64_dynamic(mod.get(), &error) || !dl::prepare_image(*mod, &error)) return {};
    if (mod->has_pt_tls && mod->tls_memsz > 0) {
        mod->tls_module_id = GuestTlsRegistry::instance().register_module(
            mod->tls_image, mod->tls_filesz, mod->tls_memsz, mod->tls_align);
    }
    if (mod->soname.empty()) mod->soname = fs::path(resolved).filename().string();
    mod->state = ModuleState::Relocating;
    modules.push_back(mod);
    created.push_back(mod);
    for (const auto& name : mod->needed_sonames) {
        if (platform_library(name)) continue;
        if (name.empty() || name.find('/') != name.npos || name == ".." || name == ".") {
            error = "invalid DT_NEEDED name";
            return {};
        }
        auto child = req.dependency();
        auto dep = map_image(name, mod->container_dir, child, created, order, error);
        if (!dep) return {};
        mod->dependencies.push_back(std::move(dep));
    }
    if (std::getenv("ARTLET_TRACE_LINKER"))
        std::fprintf(stderr, "[Artlet][Rewriter] %s bias=%llx\n", mod->display_name().c_str(), uint64_t(mod->load_bias));
    if (!relocate(*mod, error)) return {};
    order.push_back(mod);
    return mod;
}

Module Runtime::load(const std::string& spec, std::string& error, dl::Request* options,
                     const std::string& caller_dir) {
    dl::Request plain;
    auto& req = options ? *options : plain;
    dl::Modules created, order;
    auto root = map_image(spec, caller_dir, req, created, order, error);
    if (root && created.empty()) return root;
    // Register the whole dependency group before running guest resolvers.
    // Original pages stay host-NX. RELRO must follow the last resolver write.
    std::vector<std::span<const std::byte>> ranges;
    for (const auto& m : created) {
        for (const auto& r : m->load_ranges) {
            if (r.elf_flags & elf::kPfX)
                ranges.emplace_back(reinterpret_cast<const std::byte*>(r.start), r.end - r.start);
        }
    }
    const bool registered = root && engine.add_code_batch(ranges, error);
    auto finalize = [&] {
        for (const auto& m : order) {
            for (const auto& item : m->pending_ifuncs) {
                uint64_t target = 0;
                if (!item.slot || !item.resolver) {
                    error = m->display_name() + ": invalid IFUNC relocation";
                    return false;
                }
                if (!resolve_ifunc(item.resolver, target, error)) return false;
                *item.slot = target + static_cast<uint64_t>(item.addend);
            }
            m->pending_ifuncs.clear();
        }
        for (const auto& m : created)
            if (!elf::protect_a64_image(m.get(), &error)) return false;
        return !req.plan || req.plan->finish(created, &error);
    };
    if (!registered || !finalize()) {
        for (const auto& m : created) {
            if (registered) engine.remove_code(m->map_start, m->map_end);
            m->dependencies.clear();
            if (m->tls_module_id) GuestTlsRegistry::instance().unregister_module(m->tls_module_id);
        }
        modules.resize(modules.size() - created.size());
        return {};
    }
    for (const auto& m : created) {
        linker.publish(*m, root);
        procfs::publish(m, "arm64");
        register_image_mapping(*m, &linker);
        m->state = ModuleState::Relocated;
    }
    if (req.plan) req.plan->publish();
    auto run = [&](uintptr_t pc) {
        return !pc || pc == UINTPTR_MAX || engine.invoke(pc, {}, nullptr, error);
    };
    artlet::startup::Span timing("guest_init_begin", "guest_init_end");
    for (const auto& m : order) {
        m->state = ModuleState::Initializing;
        bool ok = run(m->init_func);
        for (size_t i = 0; ok && i < m->init_array_count; ++i) ok = run(m->init_array[i]);
        if (!ok) {
            for (const auto& item : created)
                if (!item->constructors_done) item->state = ModuleState::Failed;
            return {};
        }
        m->constructors_done = true;
        linker.initialized(*m);
        m->state = ModuleState::Ready;
    }
    return root;
}
}  // namespace

int Loader::dladdr_guest(const void* address, Dl_info* info) {
    if (!address || !info) return 0;
    const auto pc = uintptr_t(address);
    auto& rt = runtime();
    std::lock_guard lock(rt.mu);
    for (const auto& mod : rt.modules) {
        if (!mod->contains_address(pc) || !rt.linker.visible(*mod)) continue;
        auto sym = mod->symbolize(pc);
        *info = {};
        info->dli_fname = mod->guest_path.c_str();
        info->dli_fbase = reinterpret_cast<void*>(mod->map_start);
        if (sym.found && !sym.symbol_name.empty()) {
            auto target = pc - sym.symbol_offset;
            for (size_t i = 0; i < mod->sym_count_hint; ++i) {
                auto& s = mod->symtab[i];
                if (mod->load_bias + s.st_value != target || s.st_name >= mod->strsz) continue;
                info->dli_sname = mod->strtab + s.st_name;
                info->dli_saddr = reinterpret_cast<void*>(target);
                break;
            }
        }
        return 1;
    }
    return 0;
}

Loader& Loader::instance() {
    static Loader loader;
    return loader;
}

void Loader::configure(const GuestLoaderConfig& cfg) {
    auto& rt = runtime();
    std::lock_guard lock(rt.mu);
    rt.config = cfg;
    set_rewriter_logical_uid(cfg.logical_uid);
    configure_ndk_runtime_pack_lib64(cfg.runtime_pack_lib64);
    configure_ndk_fonts_dir(cfg.runtime_pack_lib64);
    configure_ndk_android(cfg.runtime_pack_lib64);
    configure_ndk_icu(cfg.runtime_pack_lib64);
    install_android_imports(rt.engine, rt.imports);
    set_io_root(cfg.runtime_pack_lib64);
    gfx::HostGlesDispatch::instance().set_driver_directory(cfg.runtime_pack_lib64);
}

uintptr_t Loader::native_entry(const char* path, const char* name, std::string& error) {
    auto& rt = runtime();
    dl::State::Guard use(rt.linker);
    std::lock_guard lock(rt.mu);
    auto mod = rt.load(rt.path(path), error);
    if (!mod) return 0;
    rt.linker.pin(*mod);
    auto sym = mod->lookup_defined_symbol(name);
    return sym.found ? sym.address : 0;
}

uintptr_t Loader::call_native(uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c, std::string& error) {
    Result result{};
    return runtime().engine.invoke(pc, Arguments{{a,b,c}}, &result, error) ? result.x0 : 0;
}

uintptr_t Loader::call_native4(uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, std::string& error) {
    Result result{};
    return runtime().engine.invoke(pc, Arguments{{a,b,c,d}}, &result, error) ? result.x0 : 0;
}

bool Loader::is_supported_path(const char* spec) {
    auto& rt = runtime();
    std::lock_guard lock(rt.mu);
    return elf::probe_elf_supported(rt.path(spec), elf::kEmAArch64);
}

std::shared_ptr<GuestModule> Loader::load_for_art(const char* spec, int flags, uintptr_t ns) {
    auto& rt = runtime();
    dl::State::Guard use(rt.linker);
    std::lock_guard lock(rt.mu);
    last_error.clear();
    dl::Request request;
    request.ns = ns;
    auto mod = rt.load(ns ? std::string(spec) : rt.path(spec), last_error, &request);
    if (mod) rt.linker.pin(*mod, (flags & RTLD_GLOBAL) != 0);
    if (!mod) {
        std::fprintf(stderr, "[Artlet][Rewriter] %s: %s\n", spec, last_error.c_str());
        return nullptr;
    }
    return mod;
}

void* Loader::lookup_for_art(const GuestModule& module, const char* name, const char* shorty, bool critical) {
    if (!name) return nullptr;
    if (!shorty && (std::strcmp(name, "JNI_OnLoad") == 0 || std::strcmp(name, "JNI_OnUnload") == 0))
        shorty = name;
    auto& rt = runtime();
    std::lock_guard lock(rt.mu);
    auto sym = dl::lookup_art_symbol(module, name);
    if (sym.found && sym.sym_type == elf::kSttFunc && shorty)
        return rt.jni.entry(sym.address, shorty, last_error, critical);
    return nullptr;
}

bool Loader::provides_import(const char* name) const {
    return runtime().imports.contains(name);
}

bool Loader::contains_address(const void* method) {
    return runtime().engine.contains(reinterpret_cast<uintptr_t>(method));
}

void* Loader::trampoline_for_pointer(const void* method, const char* shorty, bool critical) {
    if (!shorty) return nullptr;
    auto* entry = runtime().jni.entry(reinterpret_cast<uintptr_t>(method), shorty, last_error, critical);
    if (entry) dl::pin_address(reinterpret_cast<uintptr_t>(method));
    return entry;
}

const char* Loader::peek_last_error() const {
    return last_error.c_str();
}

std::string Loader::telemetry_json() {
    startup::snapshot("telemetry");
    auto& rt = runtime();
    std::lock_guard lock(rt.mu);
    const auto stats = rt.engine.stats();
    std::ostringstream extra;
    extra << R"(,"backend":"rewriter","processBlocks":)" << stats.blocks
          << R"(,"processDirectLinks":)" << stats.linked
          << R"(,"processSyscalls":)" << stats.syscalls
          << R"(,"processUnsupportedSyscalls":)" << stats.unsupported_syscalls
          << R"(,"processCodeBytes":)" << stats.used_bytes;
    return module_telemetry(rt.modules, "arm64-v8a", extra.str());
}

std::string Loader::format_symbolized_pc(uintptr_t pc) {
    auto& rt = runtime();
    std::lock_guard lock(rt.mu);
    for (auto& mod : rt.modules) {
        if (!mod->contains_address(pc)) continue;
        auto s = mod->symbolize(pc);
        return mod->display_name() + "!" + s.symbol_name + "+" + std::to_string(s.symbol_offset);
    }
    return {};
}

}  // namespace artlet::guest::a64
