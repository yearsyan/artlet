#include "guest/compatibility.hpp"
#include "guest/proc_maps.hpp"
#include "guest/guest_loader.hpp"

#include <dlfcn.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <unordered_set>

#include "guest/abi/guest_tls.hpp"
#include "guest/elf/apk_elf_source.hpp"
#include "guest/elf/elf_android_packed.hpp"
#include "guest/elf/elf_format.hpp"
#include "platform/pal.hpp"

extern char** environ;

namespace artlet::guest {

namespace {

thread_local std::string tl_last_error;
thread_local bool tl_has_error = false;

size_t align_down(size_t v, size_t a) {
    return v & ~(a - 1);
}

size_t align_up(size_t v, size_t a) {
    return (v + a - 1) & ~(a - 1);
}

std::string parent_dir_of_spec(const std::string& spec) {
    size_t slash = spec.rfind('/');
    return slash == std::string::npos ? "" : spec.substr(0, slash);
}

std::string basename_of_spec(const std::string& spec) {
    size_t slash = spec.rfind('/');
    return slash == std::string::npos ? spec : spec.substr(slash + 1);
}

void* materialize_symbol_address(const SymbolLookupResult& r) {
    if (!r.found) return nullptr;
    if (r.sym_type == elf::kSttGnuIfunc) {
        using IfuncResolver = uintptr_t (*)();
        auto resolver = reinterpret_cast<IfuncResolver>(r.address);
        return reinterpret_cast<void*>(resolver());
    }
    return reinterpret_cast<void*>(r.address);
}


size_t compute_symtab_count_hint(const GuestModule& mod) {
    if (mod.sysv_hash) {
        return mod.sysv_hash[1];  // nchains == symtab entry count
    }
    if (mod.gnu_hash) {
        uint32_t nbuckets = mod.gnu_hash[0];
        uint32_t symoffset = mod.gnu_hash[1];
        uint32_t bloom_size = mod.gnu_hash[2];
        if (nbuckets == 0) return symoffset;
        const auto* bloom = reinterpret_cast<const uint64_t*>(mod.gnu_hash + 4);
        const uint32_t* buckets = reinterpret_cast<const uint32_t*>(bloom + bloom_size);
        const uint32_t* chain = buckets + nbuckets;
        uint32_t max_idx = symoffset;
        for (uint32_t i = 0; i < nbuckets; ++i) {
            if (buckets[i] > max_idx) max_idx = buckets[i];
        }
        if (max_idx < symoffset) return symoffset;
        while ((chain[max_idx - symoffset] & 1u) == 0) {
            ++max_idx;
        }
        return static_cast<size_t>(max_idx) + 1;
    }
    return 0;
}

}  // namespace

GuestLoader& GuestLoader::instance() {
    // Pinned Guest mappings must outlive ART teardown.
    static GuestLoader* inst = new GuestLoader();
    return *inst;
}

GuestLoader::GuestLoader() {
    linker_.set_reclaimer([this] { unload(); });
}

void GuestLoader::unload() {
    dl::Modules retiring;
    {
        std::lock_guard lock(mu_);
        retiring = linker_.take_retired(modules_);
    }
    for (auto& m : retiring) {
        dl::run_fini(*m, [](uintptr_t fn) {
            reinterpret_cast<void (*)()>(fn)();
            return true;
        });
        GuestAbi::instance().finalize_image(*m);
    }
    for (auto& m : retiring) {
        linker_.forget(*m);
        dl::release_image(*m);
    }
}

void GuestLoader::configure(const GuestLoaderConfig& cfg) {
    std::lock_guard<std::mutex> lock(mu_);
    cfg_ = cfg;

    GuestAbiConfig abi_cfg;
    abi_cfg.logical_uid = cfg.logical_uid;
    abi_cfg.android_api_level = cfg.android_api_level;
    abi_cfg.runtime_pack_lib64 = cfg.runtime_pack_lib64;
    GuestAbi::instance().configure(abi_cfg);
    // Reserve low-index (<32) glibc pthread_key_t early (before libart.so loads) for Go runtime TLS.
    GuestTlsRegistry::instance().reserve_go_tls_key_early();
}

void GuestLoader::add_search_path(const std::string& path) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (std::find(cfg_.search_paths.begin(), cfg_.search_paths.end(), path) ==
        cfg_.search_paths.end()) {
        cfg_.search_paths.push_back(path);
    }
}

void GuestLoader::set_last_error(const std::string& err) {
    tl_last_error = err;
    tl_has_error = !err.empty();
}

const char* GuestLoader::peek_last_error() const {
    return tl_last_error.empty() ? "unknown GuestLoader error" : tl_last_error.c_str();
}

const char* GuestLoader::take_dlerror() {
    if (!tl_has_error) {
        return nullptr;
    }
    tl_has_error = false;
    return tl_last_error.c_str();
}

bool GuestLoader::is_supported_path(const char* libpath) const {
    if (!libpath || libpath[0] == '\0') {
        return false;
    }
    std::string req(libpath);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (dl::find_module(modules_, 0, req)) {
            return true;
        }
        std::string resolved;
        if (resolve_library_spec_locked(req, "", &resolved)) {
            return elf::probe_elf_supported(resolved);
        }
    }
    return elf::probe_elf_supported(req);
}

bool GuestLoader::contains_address(const void* addr) const {
    if (!addr) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& mod : modules_) {
        if (mod && mod->contains_address(p)) {
            return true;
        }
    }
    return false;
}

bool GuestLoader::is_go_runtime_pc(const void* addr) const {
    if (!addr) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& mod : modules_) {
        if (mod && mod->is_go_runtime && mod->contains_address(p)) {
            return true;
        }
    }
    return false;
}

std::shared_ptr<GuestModule> GuestLoader::load_for_art(const char* libpath, int flags, uintptr_t ns) {
    dl::State::Guard use(linker_);
    if (!libpath || libpath[0] == '\0') {
        set_last_error("loadLibrary called with empty path");
        return nullptr;
    }
    std::string err;
    dl::Request request;
    request.ns = ns;
    auto mod = load_module_internal(libpath, "", &err, &request);
    if (!mod) {
        set_last_error(err);
        std::fprintf(stderr, "[Artlet][GuestLoader] Failed to load %s: %s\n", libpath, err.c_str());
        return nullptr;
    }
    linker_.pin(*mod, (flags & RTLD_GLOBAL) != 0);
    return mod;
}

void* GuestLoader::lookup_for_art(const GuestModule& module, const char* symbol_name) {
    if (!symbol_name || !*symbol_name) return nullptr;
    return materialize_symbol_address(dl::lookup_art_symbol(module, symbol_name));
}

void* GuestLoader::dlopen_guest(const char* filename, int flags, const dl::ExtInfo* ext, uintptr_t caller) {
    dl::State::Guard use(linker_);
    std::string err;
    dl::Request options;
    options.ns = linker_.caller_namespace(caller);
    if (!options.prepare(filename, flags, ext, elf::kEmX86_64, err)) {
        set_last_error(err);
        return nullptr;
    }
    if (!filename) return linker_.acquire(1, {}, options.ns);
    std::string req = options.key(filename);
    const auto name = basename_of_spec(req);
    if (!options.from_fd()) {
        if (auto vh = GuestAbi::instance().virtual_library_handle(name))
            return linker_.acquire(uintptr_t(vh), name);
    }
    auto mod = load_module_internal(req, "", &err, &options);
    if (!mod) {
        std::fprintf(stderr, "[Artlet][GuestLoader] Nested dlopen('%s') failed: %s\n",
                     req.c_str(), err.c_str());
        set_last_error(err);
        return nullptr;
    }
    void* token = linker_.open(*mod, flags);
    if (!token) set_last_error("RTLD_NOLOAD: module not loaded");
    return token;
}

void* GuestLoader::dlsym_guest(void* handle, const char* symbol, const void* caller_pc,
                               const char* version) {
    dl::State::Guard use(linker_);
    if (!symbol || symbol[0] == '\0') {
        set_last_error("dlsym called with empty symbol name");
        return nullptr;
    }
    dl::Handle ref;
    const bool next = handle == RTLD_NEXT;
    if (!next && !linker_.resolve(handle, ref)) {
        set_last_error("invalid or closed dlopen handle");
        return nullptr;
    }
    const uintptr_t hval = ref.target;
    if (!hval) ref.ns = linker_.caller_namespace(uintptr_t(caller_pc));
    handle = reinterpret_cast<void*>(hval);
    const bool abi_version = dl::matches_version(ref.library, symbol, version, false);
    // Scoped Go inittls compatibility: Go runtime/cgo/gcc_android.c probes
    // dlsym(dlopen("libc.so", RTLD_LAZY), "android_get_device_api_level") solely to decide
    // between Bionic's fixed %fs:0x10 slot (unsafe on glibc) and its built-in dynamic
    // pthread_key_create TLS probe (safe on glibc specific_1stblock).
    if (hval == 2 && std::strcmp(symbol, "android_get_device_api_level") == 0 &&
        GuestTlsRegistry::instance().go_tls_is_ready() && is_go_runtime_pc(caller_pc)) {
        set_last_error("android_get_device_api_level deferred to dynamic TLS probe for Go runtime");
        return nullptr;
    }
    if (GuestAbi::instance().is_virtual_library_handle(handle)) {
        void* abi_sym = abi_version ? GuestAbi::instance().resolve_symbol_in_virtual_library(handle, symbol) : nullptr;
        if (abi_sym) return abi_sym;
        set_last_error(std::string("symbol not found in virtual library: ") + symbol);
        return nullptr;
    }
    if (handle == RTLD_DEFAULT || hval == 1) {
        dl::Modules snapshot;
        {
            std::lock_guard<std::mutex> lock(mu_);
            snapshot = linker_.default_scope(modules_, ref.ns, hval ? 0 : uintptr_t(caller_pc), next);
        }
        for (const auto& mod : snapshot) {
            auto r = mod->lookup_defined_symbol(symbol, version, true);
            if (r.found) {
                return materialize_symbol_address(r);
            }
        }
        void* abi_sym = abi_version ? GuestAbi::instance().resolve_symbol(symbol) : nullptr;
        if (abi_sym) return abi_sym;
        set_last_error(std::string("symbol not found in Guest namespace: ") + symbol);
        return nullptr;
    }

    std::shared_ptr<GuestModule> mod;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = std::find_if(modules_.begin(), modules_.end(),
                               [handle](const auto& m) { return m.get() == handle; });
        if (it != modules_.end()) mod = *it;
    }
    if (!mod) {
        set_last_error("invalid Guest dlopen handle passed to dlsym");
        return nullptr;
    }

    // Search target module, then its dependency closure (BFS), then explicit virtual system libs.
    std::vector<std::shared_ptr<GuestModule>> queue;
    std::unordered_set<const GuestModule*> visited;
    queue.push_back(mod);
    visited.insert(mod.get());
    for (size_t i = 0; i < queue.size(); ++i) {
        const auto& cur = queue[i];
        auto r = cur->lookup_defined_symbol(symbol, version, true);
        if (r.found) {
            return materialize_symbol_address(r);
        }
        for (const auto& dep : cur->dependencies) {
            if (dep && visited.insert(dep.get()).second) {
                queue.push_back(dep);
            }
        }
    }
    if (void* abi_sym = abi_version ? GuestAbi::instance().resolve_symbol(symbol) : nullptr) {
        return abi_sym;
    }
    set_last_error(std::string("symbol '") + symbol + "' not found in " + mod->display_name());
    return nullptr;
}

int GuestLoader::dlclose_guest(void* handle, uintptr_t caller) {
    if (linker_.close(handle, caller)) return 0;
    set_last_error("invalid or closed dlopen handle");
    return -1;
}

int GuestLoader::dladdr_guest(const void* addr, Dl_info* info) const {
    if (!addr || !info) return 0;
    std::memset(info, 0, sizeof(*info));
    const uintptr_t pc = reinterpret_cast<uintptr_t>(addr);
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& mod : modules_) {
        if (!mod || !mod->contains_address(pc) || !linker_.visible(*mod)) continue;
        auto sym = mod->symbolize(pc);
        info->dli_fname = mod->guest_path.c_str();
        info->dli_fbase = reinterpret_cast<void*>(mod->map_start);
        if (!sym.symbol_name.empty()) {
            for (size_t i = 0; i < mod->sym_count_hint; ++i) {
                const elf::Elf64Sym& s = mod->symtab[i];
                if (s.st_shndx != elf::kShnUndef && s.st_name < mod->strsz &&
                    mod->load_bias + s.st_value == pc - sym.symbol_offset) {
                    info->dli_sname = mod->strtab + s.st_name;
                    info->dli_saddr = reinterpret_cast<void*>(mod->load_bias + s.st_value);
                    break;
                }
            }
        }
        return 1;
    }
    return 0;
}

int GuestLoader::dl_iterate_phdr_guest(int (*cb)(struct dl_phdr_info*, size_t, void*),
                                       void* data) const {
    if (!cb) return 0;
    dl::State::Guard use(linker_);
    std::vector<std::shared_ptr<GuestModule>> snapshot;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& m : modules_)
            if (m && dl::enumerable(*m) && linker_.visible(*m)) snapshot.push_back(m);
    }
    const auto [adds, subs] = linker_.counts();
    for (const auto& mod : snapshot) {
        struct dl_phdr_info info{};
        info.dlpi_addr = static_cast<ElfW(Addr)>(mod->load_bias);
        info.dlpi_name = mod->guest_path.c_str();
        info.dlpi_phdr = reinterpret_cast<const ElfW(Phdr)*>(
            mod->mapped_phdrs ? mod->mapped_phdrs : mod->phdrs.data());
        info.dlpi_phnum = mod->phnum;
        info.dlpi_adds = adds;
        info.dlpi_subs = subs;
        info.dlpi_tls_modid = mod->tls_module_id;
        info.dlpi_tls_data = mod->tls_module_id > 0
                                 ? GuestTlsRegistry::instance().peek_tls_block(mod->tls_module_id)
                                 : nullptr;
        int rc = cb(&info, sizeof(info), data);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

bool GuestLoader::resolve_library_spec_locked(const std::string& request,
                                              const std::string& caller_dir,
                                              std::string* out_spec) const {
    if (request.empty()) return false;

    if (request.find("!/") != std::string::npos || request[0] == '/') {
        if (elf::probe_elf_supported(request)) {
            *out_spec = request;
            return true;
        }
    }

    const std::string base = basename_of_spec(request);

    if (!caller_dir.empty()) {
        std::string cand = caller_dir + "/" + base;
        if (elf::probe_elf_supported(cand)) {
            *out_spec = cand;
            return true;
        }
    }

    for (const auto& dir : cfg_.search_paths) {
        if (dir.empty()) continue;
        std::string cand = dir + "/" + base;
        if (elf::probe_elf_supported(cand)) {
            *out_spec = cand;
            return true;
        }
    }
    return false;
}

void GuestLoader::collect_uninitialized_deps_locked(
    const std::shared_ptr<GuestModule>& root,
    std::vector<std::shared_ptr<GuestModule>>* out) const {
    std::unordered_set<const GuestModule*> visited;
    auto dfs = [&](auto& self, const std::shared_ptr<GuestModule>& m) -> void {
        if (!m || !visited.insert(m.get()).second) return;
        if (m->state == ModuleState::Ready || m->state == ModuleState::Failed) return;
        for (const auto& dep : m->dependencies) {
            self(self, dep);
        }
        out->push_back(m);
    };
    dfs(dfs, root);
}

void GuestLoader::rollback_batch_locked(LoadBatch* batch) {
    if (!batch) return;
    for (auto it = batch->created.rbegin(); it != batch->created.rend(); ++it) {
        auto& mod = *it;
        if (!mod) continue;
        mod->state = ModuleState::Failed;
        mod->dependencies.clear();
        if (mod->tls_module_id != 0) {
            GuestTlsRegistry::instance().unregister_module(mod->tls_module_id);
            mod->tls_module_id = 0;
        }
        modules_.erase(std::remove(modules_.begin(), modules_.end(), mod), modules_.end());
    }
    batch->created.clear();
    batch->init_order.clear();
}

std::shared_ptr<GuestModule> GuestLoader::load_module_internal(const std::string& request,
                                                               const std::string& caller_dir,
                                                               std::string* error, dl::Request* options) {
    std::shared_ptr<GuestModule> mod;
    std::vector<std::shared_ptr<GuestModule>> to_init;

    {
        std::unique_lock<std::mutex> lock(mu_);

        dl::Request plain;
        auto& req = options ? *options : plain;
        std::string resolved;
        std::shared_ptr<GuestModule> existing;
        if (!dl::locate(req, request, caller_dir, cfg_.search_paths, modules_,
                        elf::kEmX86_64, resolved, existing, error)) return nullptr;
        if (existing) {
            if (existing->state == ModuleState::Ready) {
                return existing;
            }
            if (existing->state == ModuleState::Initializing) {
                if (existing->init_thread_id == std::this_thread::get_id()) {
                    // Re-entrant dlopen from inside this module's own constructor.
                    return existing;
                }
                while (existing->state == ModuleState::Initializing) {
                    init_cv_.wait(lock);
                }
                return existing;
            }
            // Module is Relocated (e.g. queued sibling dlopen during another module's ctor):
            // collect it and any uninitialized dependencies and initialize them before returning!
            mod = existing;
            collect_uninitialized_deps_locked(existing, &to_init);
        } else {

            const std::string pdir = parent_dir_of_spec(resolved);
            if (!req.ns && !pdir.empty() &&
                std::find(cfg_.search_paths.begin(), cfg_.search_paths.end(), pdir) ==
                    cfg_.search_paths.end()) {
                cfg_.search_paths.push_back(pdir);
            }

            LoadBatch batch;
            mod = map_and_relocate_locked(resolved, &batch, error, &req);
            if (!mod) {
                rollback_batch_locked(&batch);
                return nullptr;
            }

            // Commit batch: resolve deferred IFUNCs across the batch (all code segments are now RX),
            // apply PT_GNU_RELRO before publishing the group.
            for (auto& created_mod : batch.created) {
                if (!resolve_pending_ifuncs(created_mod.get(), error) ||
                    !apply_relro_protection(created_mod.get(), error)) {
                    rollback_batch_locked(&batch);
                    return nullptr;
                }
            }
            if (req.plan && !req.plan->finish(batch.created, error)) {
                rollback_batch_locked(&batch);
                return nullptr;
            }
            for (auto& created_mod : batch.created) {
                linker_.publish(*created_mod, mod);
                procfs::publish(created_mod, "x86_64");
            }
            if (req.plan) req.plan->publish();

            if (mod->state == ModuleState::Initializing &&
                mod->init_thread_id != std::this_thread::get_id()) {
                while (mod->state == ModuleState::Initializing) {
                    init_cv_.wait(lock);
                }
                return mod;
            }

            // Collect full uninitialized dependency closure (including any pre-existing dependency
            // currently Initializing on another thread!) so run_constructors_unlocked waits for
            // dependencies to reach Ready before running the new module's constructor.
            collect_uninitialized_deps_locked(mod, &to_init);
        }
    }

    // Run ELF constructors in dependency-first topological order WITHOUT holding mu_.
    // Each module transitions to Initializing right before its own constructor runs.
    run_constructors_unlocked(to_init);

    return mod;
}

std::shared_ptr<GuestModule> GuestLoader::map_and_relocate_locked(
    const std::string& resolved_spec,
    LoadBatch* batch,
    std::string* error, dl::Request* options) {
    elf::ElfSourceBlob blob;
    dl::Request plain;
    if (!(options ? *options : plain).read(resolved_spec, blob, error, elf::kEmX86_64)) {
        return nullptr;
    }

    auto& req = options ? *options : plain;
    if (auto existing = dl::find_module(modules_, req.ns, blob.canonical_id)) return existing;
    auto mod = std::make_shared<GuestModule>();
    mod->namespace_id = req.ns;
    mod->canonical_id = blob.canonical_id;
    mod->source_kind = blob.source_kind;
    mod->source_path = blob.container_path;
    mod->source_offset = blob.data_offset;
    mod->container_dir = parent_dir_of_spec(blob.canonical_id);

    if (!map_elf_segments(blob.bytes, mod.get(), error, req.plan.get())) {
        mod->state = ModuleState::Failed;
        return nullptr;
    }
    mod->state = ModuleState::Mapped;

    if (!parse_dynamic_section(mod.get(), error) || !dl::prepare_image(*mod, error)) {
        mod->state = ModuleState::Failed;
        return nullptr;
    }

    // Deduplicate by SONAME if an alias path points to an already loaded SONAME.
    if (!mod->soname.empty() && !(options && (options->force || blob.source_kind == "fd"))) {
        if (auto existing = dl::find_module(modules_, req.ns, mod->soname)) return existing;
    }

    // Reject unsupported ELF features cleanly BEFORE publishing or touching dependencies.
    if ((mod->dt_flags & elf::kDfStaticTls) != 0) {
        mod->state = ModuleState::Failed;
        if (error) {
            *error = mod->display_name() +
                     ": DF_STATIC_TLS (initial-exec TLS) is unsupported under glibc host; "
                     "recompile without -ftls-model=initial-exec";
        }
        return nullptr;
    }
    if (mod->has_android_packed_rel) {
        mod->state = ModuleState::Failed;
        if (error) {
            *error = mod->display_name() +
                     ": DT_ANDROID_REL (non-RELA) is unsupported on x86_64 ELF64";
        }
        return nullptr;
    }
    if (mod->is_go_runtime) {
        if (!GuestTlsRegistry::instance().go_tls_is_ready()) {
            mod->state = ModuleState::Failed;
            if (error) {
                *error = mod->display_name() +
                         ": Android Go runtime detected but reserved low-index glibc TLS slot "
                         "is unavailable; refusing unsafe %fs:0x10 load";
            }
            return nullptr;
        }
        std::fprintf(stderr,
                     "[Artlet][GuestLoader] Go runtime detected in %s; using reserved glibc "
                     "TLS slot (key=%u, offset=0x%zx)\n",
                     mod->display_name().c_str(),
                     static_cast<unsigned>(GuestTlsRegistry::instance().go_tls_reserved_key()),
                     GuestTlsRegistry::instance().go_tls_verified_offset());
    }

    // Register dynamic ELF TLS (PT_TLS) module ID before relocations so R_X86_64_DTPMOD64
    // for self and sibling dependencies can immediately obtain the module ID.
    if (mod->has_pt_tls) {
        mod->tls_module_id = GuestTlsRegistry::instance().register_module(
            mod->tls_image, mod->tls_filesz, mod->tls_memsz, mod->tls_align);
    }

    // Publish into namespace registries BEFORE loading DT_NEEDED to safely break cyclic graphs.
    modules_.push_back(mod);
    batch->created.push_back(mod);

    // Recursively load non-virtual DT_NEEDED Guest dependencies.
    for (const auto& dep_name : mod->needed_sonames) {
        if (GuestAbi::instance().is_virtual_system_library(dep_name)) {
            continue;
        }
        std::shared_ptr<GuestModule> dep;
        dl::Request child = req.dependency();
        std::string path;
        if (!dl::locate(child, dep_name, mod->container_dir, cfg_.search_paths, modules_,
                        elf::kEmX86_64, path, dep, error)) return nullptr;
        if (!dep) dep = map_and_relocate_locked(path, batch, error, &child);
        if (!dep) return nullptr;
        mod->dependencies.push_back(std::move(dep));
    }

    mod->state = ModuleState::Relocating;
    if (!apply_relocations_locked(mod.get(), error)) {
        return nullptr;
    }

    // Apply code/rodata protections (PF_X -> RX) here; deferred IFUNCs and PT_GNU_RELRO
    // finalize once the entire batch has mapped and set PF_X so cyclic IFUNCs are safe.
    if (!apply_code_protections(mod.get(), error)) {
        return nullptr;
    }

    mod->state = ModuleState::Relocated;

    batch->init_order.push_back(mod);
    return mod;
}

bool GuestLoader::map_elf_segments(const std::vector<uint8_t>& blob,
                                   GuestModule* mod,
                                   std::string* error, dl::LoadPlan* plan) {
    elf::Elf64Ehdr eh{};
    std::memcpy(&eh, blob.data(), sizeof(eh));
    mod->phnum = eh.e_phnum;
    mod->phdrs.resize(eh.e_phnum);
    std::memcpy(mod->phdrs.data(), blob.data() + eh.e_phoff,
                static_cast<size_t>(eh.e_phnum) * sizeof(elf::Elf64Phdr));

    const size_t ps = pal::page_size();
    uint64_t min_vaddr = UINT64_MAX;
    uint64_t max_vaddr = 0;
    size_t max_align = ps;
    size_t load_count = 0;

    elf::Elf64Phdr tls_phdr{};

    for (const auto& ph : mod->phdrs) {
        if (ph.p_type == elf::kPtNote) {
            extract_gnu_build_id(blob, ph, &mod->build_id);
        } else if (ph.p_type == elf::kPtTls) {
            if (ph.p_filesz > ph.p_memsz) {
                if (error) *error = "ELF PT_TLS has p_filesz > p_memsz";
                return false;
            }
            if (ph.p_offset > blob.size() || ph.p_filesz > blob.size() - ph.p_offset) {
                if (error) *error = "ELF PT_TLS file range out of bounds";
                return false;
            }
            mod->has_pt_tls = true;
            tls_phdr = ph;
        } else if (ph.p_type == elf::kPtGnuRelro) {
            mod->has_relro = true;
            mod->relro_vaddr = static_cast<uintptr_t>(ph.p_vaddr);
            mod->relro_memsz = static_cast<size_t>(ph.p_memsz);
        } else if (ph.p_type == elf::kPtLoad) {
            if (ph.p_memsz == 0) continue;
            if (ph.p_filesz > ph.p_memsz) {
                if (error) *error = "ELF PT_LOAD has p_filesz > p_memsz";
                return false;
            }
            if (ph.p_offset > blob.size() || ph.p_filesz > blob.size() - ph.p_offset) {
                if (error) *error = "ELF PT_LOAD file range out of bounds";
                return false;
            }
            if ((ph.p_flags & elf::kPfW) != 0 && (ph.p_flags & elf::kPfX) != 0) {
                if (error) *error = "ELF PT_LOAD violates W^X (both PF_W and PF_X set)";
                return false;
            }
            if (ph.p_vaddr > UINT64_MAX - ph.p_memsz) {
                if (error) *error = "ELF PT_LOAD virtual address overflow";
                return false;
            }
            ++load_count;
            uint64_t seg_start = align_down(static_cast<size_t>(ph.p_vaddr), ps);
            uint64_t seg_end = align_up(static_cast<size_t>(ph.p_vaddr + ph.p_memsz), ps);
            if (seg_start < min_vaddr) min_vaddr = seg_start;
            if (seg_end > max_vaddr) max_vaddr = seg_end;
            if (ph.p_align > max_align && (ph.p_align & (ph.p_align - 1)) == 0 &&
                ph.p_align <= 64u * 1024u * 1024u) {
                max_align = static_cast<size_t>(ph.p_align);
            }
        }
    }

    if (load_count == 0 || min_vaddr >= max_vaddr) {
        if (error) *error = "ELF contains no loadable PT_LOAD segments";
        return false;
    }

    const size_t total_span = static_cast<size_t>(max_vaddr - min_vaddr);
    if (!dl::reserve_image(plan, total_span, max_align, &mod->memory, error)) {
        return false;
    }

    mod->map_start = reinterpret_cast<uintptr_t>(mod->memory.base());
    mod->map_end = mod->map_start + mod->memory.size();
    mod->load_bias = mod->map_start - static_cast<uintptr_t>(min_vaddr);

    for (const auto& ph : mod->phdrs) {
        if (ph.p_type != elf::kPtLoad || ph.p_memsz == 0) {
            continue;
        }
        const size_t seg_start_off =
            align_down(static_cast<size_t>(ph.p_vaddr - min_vaddr), ps);
        const size_t seg_end_off =
            align_up(static_cast<size_t>((ph.p_vaddr - min_vaddr) + ph.p_memsz), ps);
        const size_t seg_len = seg_end_off - seg_start_off;

        if (!mod->memory.make_writable(seg_start_off, seg_len, error)) {
            return false;
        }

        uint8_t* dst = reinterpret_cast<uint8_t*>(mod->load_bias + ph.p_vaddr);
        if (ph.p_filesz > 0) {
            std::memcpy(dst, blob.data() + ph.p_offset, static_cast<size_t>(ph.p_filesz));
        }
        if (ph.p_memsz > ph.p_filesz) {
            size_t file_end_off = static_cast<size_t>((ph.p_vaddr - min_vaddr) + ph.p_filesz);
            size_t next_page_off = align_up(file_end_off, ps);
            size_t mem_end_off = static_cast<size_t>((ph.p_vaddr - min_vaddr) + ph.p_memsz);
            size_t zero_end = std::min(next_page_off, mem_end_off);
            if (zero_end > file_end_off) {
                std::memset(mod->memory.base() + file_end_off, 0, zero_end - file_end_off);
            }
        }

        mod->load_ranges.push_back(LoadRange{
            static_cast<uintptr_t>(mod->load_bias + ph.p_vaddr),
            static_cast<uintptr_t>(mod->load_bias + ph.p_vaddr + ph.p_memsz),
            ph.p_flags,
            seg_start_off,
            seg_len,
        });

        if (eh.e_phoff >= ph.p_offset &&
            eh.e_phoff + static_cast<uint64_t>(eh.e_phnum) * sizeof(elf::Elf64Phdr) <=
                ph.p_offset + ph.p_filesz) {
            mod->mapped_phdrs = reinterpret_cast<const elf::Elf64Phdr*>(
                mod->load_bias + ph.p_vaddr + (eh.e_phoff - ph.p_offset));
        }
    }

    if (mod->has_pt_tls) {
        mod->tls_filesz = static_cast<size_t>(tls_phdr.p_filesz);
        mod->tls_memsz = static_cast<size_t>(tls_phdr.p_memsz);
        mod->tls_align = tls_phdr.p_align > 0 ? static_cast<size_t>(tls_phdr.p_align) : 1;
        if (mod->tls_filesz > 0) {
            uintptr_t tls_vaddr = static_cast<uintptr_t>(mod->load_bias + tls_phdr.p_vaddr);
            if (!mod->contains_address(tls_vaddr) ||
                !mod->contains_address(tls_vaddr + mod->tls_filesz - 1)) {
                if (error) *error = "ELF PT_TLS init image lies outside mapped PT_LOAD segments";
                return false;
            }
            mod->tls_image = reinterpret_cast<const void*>(tls_vaddr);
        }
    }

    for (const auto& ph : mod->phdrs) {
        if (ph.p_type == elf::kPtDynamic) {
            mod->dynamic = reinterpret_cast<const elf::Elf64Dyn*>(mod->load_bias + ph.p_vaddr);
            mod->dynamic_count = static_cast<size_t>(ph.p_memsz / sizeof(elf::Elf64Dyn));
        } else if (ph.p_type == elf::kPtGnuEhFrame) {
            mod->eh_frame_hdr = static_cast<uintptr_t>(mod->load_bias + ph.p_vaddr);
        }
    }

    return true;
}

bool GuestLoader::parse_dynamic_section(GuestModule* mod, std::string* error) {
    if (!mod->dynamic || mod->dynamic_count == 0) {
        if (error) *error = mod->display_name() + ": missing PT_DYNAMIC segment";
        return false;
    }

    std::vector<uint64_t> needed_offsets;
    uint64_t soname_offset = UINT64_MAX;
    size_t rela_sz = 0;
    size_t jmprel_sz = 0;
    size_t relr_sz = 0;
    size_t init_array_sz = 0;
    size_t fini_array_sz = 0;

    for (size_t i = 0; i < mod->dynamic_count; ++i) {
        const elf::Elf64Dyn& d = mod->dynamic[i];
        if (d.d_tag == elf::kDtNull) break;
        switch (d.d_tag) {
            case elf::kDtNeeded:
                needed_offsets.push_back(d.d_un.d_val);
                break;
            case elf::kDtSoname:
                soname_offset = d.d_un.d_val;
                break;
            case elf::kDtStrTab:
                mod->strtab = reinterpret_cast<const char*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtStrSz:
                mod->strsz = static_cast<size_t>(d.d_un.d_val);
                break;
            case elf::kDtSymTab:
                mod->symtab = reinterpret_cast<const elf::Elf64Sym*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtGnuHash:
                mod->gnu_hash = reinterpret_cast<const uint32_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtHash:
                mod->sysv_hash = reinterpret_cast<const uint32_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtVerSym:
                mod->versym = reinterpret_cast<const uint16_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtVerDef:
                mod->verdef = reinterpret_cast<const uint8_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtVerDefNum:
                mod->verdef_num = static_cast<uint32_t>(d.d_un.d_val);
                break;
            case elf::kDtVerNeed:
                mod->verneed = reinterpret_cast<const uint8_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtVerNeedNum:
                mod->verneed_num = static_cast<uint32_t>(d.d_un.d_val);
                break;
            case elf::kDtRela:
                mod->rela = reinterpret_cast<const elf::Elf64Rela*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtRelaSz:
                rela_sz = static_cast<size_t>(d.d_un.d_val);
                break;
            case elf::kDtJmpRel:
                mod->jmprel = reinterpret_cast<const elf::Elf64Rela*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtPltRelSz:
                jmprel_sz = static_cast<size_t>(d.d_un.d_val);
                break;
            case elf::kDtRelr:
            case elf::kDtAndroidRelr:
                mod->relr = reinterpret_cast<const uint64_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtRelrSz:
            case elf::kDtAndroidRelrSz:
                relr_sz = static_cast<size_t>(d.d_un.d_val);
                break;
            case elf::kDtAndroidRel:
                mod->has_android_packed_rel = true;
                break;
            case elf::kDtAndroidRela:
                mod->android_packed_rela =
                    reinterpret_cast<const uint8_t*>(mod->load_bias + d.d_un.d_ptr);
                mod->has_android_packed_rela = true;
                break;
            case elf::kDtAndroidRelaSz:
                mod->android_packed_rela_sz = static_cast<size_t>(d.d_un.d_val);
                break;
            case elf::kDtInit:
                mod->init_func = static_cast<uintptr_t>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtInitArray:
                mod->init_array = reinterpret_cast<const uintptr_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtInitArraySz:
                init_array_sz = static_cast<size_t>(d.d_un.d_val);
                break;
            case elf::kDtFini:
                mod->fini_func = static_cast<uintptr_t>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtFiniArray:
                mod->fini_array = reinterpret_cast<const uintptr_t*>(mod->load_bias + d.d_un.d_ptr);
                break;
            case elf::kDtFiniArraySz:
                fini_array_sz = static_cast<size_t>(d.d_un.d_val);
                break;
            case elf::kDtSymbolic:
                mod->has_symbolic = true;
                break;
            case elf::kDtFlags:
                mod->dt_flags = d.d_un.d_val;
                if ((mod->dt_flags & elf::kDfSymbolic) != 0) mod->has_symbolic = true;
                break;
            case elf::kDtFlags1:
                mod->dt_flags_1 = d.d_un.d_val;
                break;
            default:
                break;
        }
    }

    if (!mod->strtab || !mod->symtab) {
        if (error) *error = mod->display_name() + ": missing DT_STRTAB or DT_SYMTAB";
        return false;
    }

    mod->rela_count = rela_sz / sizeof(elf::Elf64Rela);
    mod->jmprel_count = jmprel_sz / sizeof(elf::Elf64Rela);
    mod->relr_count = relr_sz / sizeof(uint64_t);
    mod->init_array_count = init_array_sz / sizeof(uintptr_t);
    mod->fini_array_count = fini_array_sz / sizeof(uintptr_t);
    mod->sym_count_hint = compute_symtab_count_hint(*mod);

    if (soname_offset != UINT64_MAX && soname_offset < mod->strsz) {
        mod->soname = mod->strtab + soname_offset;
    }
    for (uint64_t off : needed_offsets) {
        if (off < mod->strsz) {
            mod->needed_sonames.emplace_back(mod->strtab + off);
        }
    }

    return true;
}

bool GuestLoader::resolve_symbol_for_reloc_locked(const GuestModule& requester,
                                                  const dl::Scope& scope,
                                                  const char* sym_name,
                                                  const char* sym_version,
                                                  bool is_weak,
                                                  ResolvedSymbol* out,
                                                  std::string* error) const {
    *out = ResolvedSymbol{};

    // 1. Module-local protected symbol or DT_SYMBOLIC preference.
    {
        auto local = requester.lookup_defined_symbol(sym_name, sym_version);
        if (local.found && (local.is_protected || requester.has_symbolic)) {
            out->address = local.address;
            out->raw_value = local.raw_value;
            out->sym_type = local.sym_type;
            out->defining_module = &requester;
            out->is_defined = true;
            return true;
        }
    }

    // 2. Global load order followed by the local group preserves interposition
    // for C++ RTTI without binding to unrelated local or closed modules.
    ResolvedSymbol weak_candidate{};
    bool has_weak = false;
    for (const auto* m : scope) {
        auto r = m->lookup_defined_symbol(sym_name, sym_version);
        if (r.found) {
            if (!r.is_weak) {
                out->address = r.address;
                out->raw_value = r.raw_value;
                out->sym_type = r.sym_type;
                out->defining_module = m;
                out->is_defined = true;
                return true;
            }
            if (!has_weak) {
                weak_candidate.address = r.address;
                weak_candidate.raw_value = r.raw_value;
                weak_candidate.sym_type = r.sym_type;
                weak_candidate.defining_module = m;
                weak_candidate.is_defined = true;
                has_weak = true;
            }
        }
    }

    // 3. Explicit Guest Bionic / NDK ABI export table (NEVER arbitrary host RTLD_DEFAULT).
    if (void* abi_ptr = GuestAbi::instance().resolve_symbol(sym_name, sym_version)) {
        out->address = reinterpret_cast<uintptr_t>(abi_ptr);
        out->raw_value = out->address;
        out->sym_type = elf::kSttFunc;
        out->defining_module = nullptr;
        out->is_defined = true;
        return true;
    }

    if (has_weak) {
        *out = weak_candidate;
        return true;
    }

    // 4. Undefined weak symbols legitimately resolve to 0.
    if (is_weak) {
        out->address = 0;
        out->raw_value = 0;
        out->is_defined = false;
        return true;
    }

    artlet::guest::compat::missing_import(requester.display_name(), sym_name);
    if (error) {
        *error = requester.display_name() + ": unresolved symbol '" + sym_name +
                 (sym_version && sym_version[0] ? (std::string("@") + sym_version) : "") + "'";
    }
    return false;
}

bool GuestLoader::apply_relocations_locked(GuestModule* mod, std::string* error) {
    const auto scope = linker_.relocation_scope(*mod, modules_);
    // 1. Apply DT_RELR / DT_ANDROID_RELR compressed relative relocations if present.
    if (mod->relr && mod->relr_count > 0) {
        uint64_t* where = nullptr;
        for (size_t i = 0; i < mod->relr_count; ++i) {
            uint64_t entry = mod->relr[i];
            if ((entry & 1ull) == 0) {
                uintptr_t addr = mod->load_bias + static_cast<uintptr_t>(entry);
                if (!mod->contains_address(addr)) {
                    if (error) *error = mod->display_name() + ": RELR address outside mapped segments";
                    return false;
                }
                where = reinterpret_cast<uint64_t*>(addr);
                *where += mod->load_bias;
                ++where;
                ++mod->relocations_applied;
            } else {
                if (!where) {
                    if (error) *error = mod->display_name() + ": malformed RELR bitmap before base";
                    return false;
                }
                uint64_t bitmap = entry >> 1;
                for (int bit = 0; bit < 63; ++bit) {
                    if ((bitmap & (1ull << bit)) != 0) {
                        uintptr_t addr = reinterpret_cast<uintptr_t>(where + bit);
                        if (!mod->contains_address(addr)) {
                            if (error) *error = mod->display_name() + ": RELR bitmap target out of bounds";
                            return false;
                        }
                        where[bit] += mod->load_bias;
                        ++mod->relocations_applied;
                    }
                }
                where += 63;
            }
        }
    }

    auto resolve_sym_entry = [&](uint32_t sym_idx, ResolvedSymbol* out) -> bool {
        *out = ResolvedSymbol{};
        if (sym_idx == 0) {
            out->defining_module = mod;
            return true;
        }
        const elf::Elf64Sym& sym = mod->symtab[sym_idx];
        const bool is_weak = (elf::sym_bind(sym.st_info) == elf::kStbWeak);
        if (sym.st_shndx != elf::kShnUndef && elf::sym_bind(sym.st_info) == elf::kStbLocal) {
            out->address = mod->load_bias + sym.st_value;
            out->raw_value = sym.st_value;
            out->sym_type = elf::sym_type(sym.st_info);
            out->defining_module = mod;
            out->is_defined = true;
            return true;
        }
        if (sym.st_name >= mod->strsz) {
            if (error) *error = mod->display_name() + ": invalid sym st_name";
            return false;
        }
        const char* name = mod->strtab + sym.st_name;
        const char* ver = mod->required_version_for_sym(sym_idx);
        if (!resolve_symbol_for_reloc_locked(*mod, scope, name, ver, is_weak, out, error)) return false;
        mod->record_provider(out->defining_module);
        return true;
    };

    auto process_table = [&](const elf::Elf64Rela* table, size_t count) -> bool {
        for (size_t i = 0; i < count; ++i) {
            const elf::Elf64Rela& rel = table[i];
            const uint32_t type = elf::rela_type(rel.r_info);
            const uint32_t sym_idx = elf::rela_sym(rel.r_info);
            const uintptr_t target_addr = mod->load_bias + static_cast<uintptr_t>(rel.r_offset);

            if (!mod->contains_address(target_addr)) {
                if (error) {
                    *error = mod->display_name() + ": relocation offset outside mapped segments";
                }
                return false;
            }

            auto* slot = reinterpret_cast<uint64_t*>(target_addr);

            switch (type) {
                case elf::kRX86_64None:
                    break;

                case elf::kRX86_64Relative:
                    *slot = static_cast<uint64_t>(
                        static_cast<int64_t>(mod->load_bias) + rel.r_addend);
                    ++mod->relocations_applied;
                    break;

                case elf::kRX86_64_64:
                case elf::kRX86_64GlobDat:
                case elf::kRX86_64JumpSlot: {
                    ResolvedSymbol resolved{};
                    if (!resolve_sym_entry(sym_idx, &resolved)) {
                        return false;
                    }
                    if (resolved.is_defined && resolved.sym_type == elf::kSttGnuIfunc) {
                        mod->pending_ifuncs.push_back(PendingIfunc{
                            slot,
                            resolved.address,
                            type == elf::kRX86_64_64 ? rel.r_addend : 0,
                        });
                    } else if (type == elf::kRX86_64_64) {
                        *slot = static_cast<uint64_t>(
                            static_cast<int64_t>(resolved.address) + rel.r_addend);
                    } else {
                        *slot = static_cast<uint64_t>(resolved.address);
                    }
                    ++mod->relocations_applied;
                    break;
                }

                case elf::kRX86_64IRelative: {
                    // Defer execution until PF_X is set (before PT_GNU_RELRO).
                    mod->pending_ifuncs.push_back(PendingIfunc{
                        slot,
                        static_cast<uintptr_t>(static_cast<int64_t>(mod->load_bias) + rel.r_addend),
                        0,
                    });
                    ++mod->relocations_applied;
                    break;
                }

                case elf::kRX86_64DtpMod64: {
                    if (sym_idx == 0) {
                        if (mod->tls_module_id == 0) {
                            if (error) {
                                *error = mod->display_name() +
                                         ": R_X86_64_DTPMOD64 (sym=0) without PT_TLS segment";
                            }
                            return false;
                        }
                        *slot = mod->tls_module_id;
                    } else {
                        ResolvedSymbol resolved{};
                        if (!resolve_sym_entry(sym_idx, &resolved)) {
                            return false;
                        }
                        if (!resolved.is_defined) {
                            *slot = 0;  // undefined weak TLS symbol
                        } else if (!resolved.defining_module ||
                                   resolved.defining_module->tls_module_id == 0) {
                            if (error) {
                                *error = mod->display_name() +
                                         ": R_X86_64_DTPMOD64 defining module has no PT_TLS";
                            }
                            return false;
                        } else {
                            *slot = resolved.defining_module->tls_module_id;
                        }
                    }
                    ++mod->relocations_applied;
                    break;
                }

                case elf::kRX86_64DtpOff64: {
                    if (sym_idx == 0) {
                        *slot = static_cast<uint64_t>(rel.r_addend);
                    } else {
                        ResolvedSymbol resolved{};
                        if (!resolve_sym_entry(sym_idx, &resolved)) {
                            return false;
                        }
                        // For STT_TLS symbols, raw_value (st_value) is already the TLS block offset.
                        *slot = static_cast<uint64_t>(
                            static_cast<int64_t>(resolved.raw_value) + rel.r_addend);
                    }
                    ++mod->relocations_applied;
                    break;
                }

                case elf::kRX86_64TpOff64:
                    if (error) {
                        *error = mod->display_name() +
                                 ": unsupported static TLS relocation R_X86_64_TPOFF64";
                    }
                    return false;

                default:
                    if (error) {
                        *error = mod->display_name() + ": unsupported x86_64 relocation type " +
                                 std::to_string(type);
                    }
                    return false;
            }
        }
        return true;
    };

    // 2. Apply DT_ANDROID_RELA (APS2 packed relocations) if present.
    if (mod->has_android_packed_rela) {
        if (!mod->android_packed_rela || mod->android_packed_rela_sz < 4) {
            if (error) *error = mod->display_name() + ": invalid DT_ANDROID_RELA pointer or size";
            return false;
        }
        uintptr_t start_addr = reinterpret_cast<uintptr_t>(mod->android_packed_rela);
        if (!mod->contains_address(start_addr) ||
            !mod->contains_address(start_addr + mod->android_packed_rela_sz - 1)) {
            if (error) *error = mod->display_name() + ": DT_ANDROID_RELA range outside mapped segments";
            return false;
        }
        std::vector<elf::Elf64Rela> decoded;
        if (!elf::decode_android_packed_rela(mod->android_packed_rela, mod->android_packed_rela_sz,
                                             &decoded, error)) {
            return false;
        }
        if (!decoded.empty() && !process_table(decoded.data(), decoded.size())) {
            return false;
        }
    }

    // 3. Apply standard DT_RELA and DT_JMPREL tables.
    if (mod->rela && mod->rela_count > 0 && !process_table(mod->rela, mod->rela_count)) {
        return false;
    }
    if (mod->jmprel && mod->jmprel_count > 0 && !process_table(mod->jmprel, mod->jmprel_count)) {
        return false;
    }
    return true;
}

bool GuestLoader::apply_code_protections(GuestModule* mod, std::string* error) {
    for (const auto& r : mod->load_ranges) {
        pal::MemProt prot = pal::MemProt::None;
        if ((r.elf_flags & elf::kPfR) != 0) prot = prot | pal::MemProt::Read;
        if ((r.elf_flags & elf::kPfW) != 0) prot = prot | pal::MemProt::Write;
        if ((r.elf_flags & elf::kPfX) != 0) prot = prot | pal::MemProt::Exec;
        if (!mod->memory.protect(r.region_offset, r.region_size, prot, error)) {
            return false;
        }
    }
    return true;
}

bool GuestLoader::resolve_pending_ifuncs(GuestModule* mod, std::string* error) {
    using IfuncResolver = uintptr_t (*)();
    for (const auto& item : mod->pending_ifuncs) {
        if (!item.slot || item.resolver == 0) {
            if (error) *error = mod->display_name() + ": invalid IFUNC relocation entry";
            return false;
        }
        auto resolver = reinterpret_cast<IfuncResolver>(item.resolver);
        uintptr_t resolved = resolver();
        *item.slot = static_cast<uint64_t>(static_cast<int64_t>(resolved) + item.addend);
    }
    mod->pending_ifuncs.clear();
    return true;
}

bool GuestLoader::apply_relro_protection(GuestModule* mod, std::string* error) {
    // Protect [PAGE_START(relro_start), PAGE_START(relro_end)) read-only.
    // Rounding end DOWN matches Bionic linker_phdr.cpp so writable .data on the trailing partial
    // page is never accidentally marked read-only.
    if (mod->has_relro && mod->relro_memsz > 0) {
        const size_t ps = pal::page_size();
        const uintptr_t relro_start = mod->load_bias + mod->relro_vaddr;
        const uintptr_t relro_end = relro_start + mod->relro_memsz;
        if (relro_start >= mod->map_start && relro_end <= mod->map_end) {
            const size_t start_off = align_down(static_cast<size_t>(relro_start - mod->map_start), ps);
            const size_t end_off = align_down(static_cast<size_t>(relro_end - mod->map_start), ps);
            if (end_off > start_off) {
                if (!mod->memory.protect(start_off, end_off - start_off, pal::MemProt::Read, error)) {
                    return false;
                }
            }
        }
    }
    return true;
}

void GuestLoader::run_constructors_unlocked(
    const std::vector<std::shared_ptr<GuestModule>>& init_order) {
    using InitFn = void (*)(int, char**, char**);
    char* empty_argv[1] = {nullptr};

    for (const auto& mod : init_order) {
        if (!mod) continue;
        {
            std::unique_lock<std::mutex> lock(mu_);
            while (mod->state == ModuleState::Initializing &&
                   mod->init_thread_id != std::this_thread::get_id()) {
                init_cv_.wait(lock);
            }
            if (mod->state == ModuleState::Ready || mod->state == ModuleState::Failed ||
                mod->state == ModuleState::Initializing) {
                continue;
            }
            mod->state = ModuleState::Initializing;
            mod->constructors_started = true;
            mod->init_thread_id = std::this_thread::get_id();
        }

        if (mod->init_func != 0) {
            auto fn = reinterpret_cast<InitFn>(mod->init_func);
            fn(0, empty_argv, environ);
        }
        if (mod->init_array && mod->init_array_count > 0) {
            for (size_t i = 0; i < mod->init_array_count; ++i) {
                uintptr_t entry = mod->init_array[i];
                if (entry != 0 && entry != static_cast<uintptr_t>(-1)) {
                    auto fn = reinterpret_cast<InitFn>(entry);
                    fn(0, empty_argv, environ);
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            mod->constructors_done = true;
            linker_.initialized(*mod);
            mod->state = ModuleState::Ready;
            mod->init_thread_id = std::thread::id{};
        }
        init_cv_.notify_all();
    }
}

SymbolizeResult GuestLoader::symbolize_pc(uintptr_t pc) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& mod : modules_) {
        if (mod && mod->contains_address(pc)) {
            return mod->symbolize(pc);
        }
    }
    return SymbolizeResult{};
}

std::string GuestLoader::format_symbolized_pc(uintptr_t pc) const {
    auto s = symbolize_pc(pc);
    if (!s.found) return "";
    char buf[512];
    if (!s.symbol_name.empty()) {
        std::snprintf(buf, sizeof(buf), "%s+0x%llx (%s+0x%llx) build-id=%s guest=%s",
                      s.module_name.c_str(),
                      static_cast<unsigned long long>(s.module_offset),
                      s.symbol_name.c_str(),
                      static_cast<unsigned long long>(s.symbol_offset),
                      s.build_id.empty() ? "none" : s.build_id.c_str(),
                      s.canonical_id.c_str());
    } else {
        std::snprintf(buf, sizeof(buf), "%s+0x%llx build-id=%s guest=%s",
                      s.module_name.c_str(),
                      static_cast<unsigned long long>(s.module_offset),
                      s.build_id.empty() ? "none" : s.build_id.c_str(),
                      s.canonical_id.c_str());
    }
    return buf;
}

std::string GuestLoader::telemetry_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    return module_telemetry(modules_, "x86_64");
}

}  // namespace artlet::guest
