#include "guest/compatibility.hpp"
#include "guest/proc_maps.hpp"
#include "guest/translate/aarch64_elf_loader.hpp"
#include "platform/startup_trace.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_set>

#include "guest/abi/guest_tls.hpp"
#include "guest/elf/apk_elf_source.hpp"
#include "guest/elf/elf_format.hpp"
#include "guest/translate/abi_bindings.hpp"
#include "guest/translate/stub_arena.hpp"
#include "platform/pal.hpp"

extern char** environ;

namespace artlet::guest::translate {

namespace {

thread_local std::string tl_a64_dlerror;
thread_local bool tl_a64_has_dlerror = false;

void set_a64_dlerror(const std::string& err) {
    tl_a64_dlerror = err;
    tl_a64_has_dlerror = !err.empty();
}

std::string parent_dir(const std::string& spec) {
    size_t slash = spec.rfind('/');
    return slash == std::string::npos ? "" : spec.substr(0, slash);
}

std::string base_name(const std::string& spec) {
    size_t slash = spec.rfind('/');
    return slash == std::string::npos ? spec : spec.substr(slash + 1);
}

struct A64IfuncArg {
    uint64_t size;
    uint64_t hwcap;
    uint64_t hwcap2;
};
constexpr uint64_t kIfuncArgHwcapBit = 1ull << 62;

}  // namespace

AArch64ElfLoader& AArch64ElfLoader::instance() {
    static AArch64ElfLoader* inst = new AArch64ElfLoader();
    return *inst;
}

AArch64ElfLoader::AArch64ElfLoader() {
    linker_.set_reclaimer([this] { unload(); });
}

void AArch64ElfLoader::unload() {
    dl::Modules retiring;
    {
        std::lock_guard lock(mu_);
        retiring = linker_.take_retired(modules_);
    }
    for (auto& m : retiring) {
        dl::run_fini(*m, [](uintptr_t pc) {
            GuestThreadContext::current().invoke_u64(pc);
            return true;
        });
        AArch64AbiRegistry::instance().finalize_image(*m);
    }
    if (retiring.empty()) return;
    auto& engine = Arm64Engine::instance();
    std::unique_lock lock(engine.code_map_mutex());
    for (auto& m : retiring) {
        engine.invalidate_code_range(m->map_start, m->map_end - m->map_start);
        linker_.forget(*m);
        dl::release_image(*m);
    }
}

bool AArch64ElfLoader::contains_address(const void* addr) const {
    std::lock_guard guard(mu_);
    for (const auto& mod : modules_) {
        if (mod->contains_address(reinterpret_cast<uintptr_t>(addr))) return true;
    }
    return false;
}

std::string AArch64ElfLoader::telemetry_json() const {
    std::lock_guard guard(mu_);
    return module_telemetry(modules_, "arm64-v8a", R"(,"backend":"dynarmic")");
}

void AArch64ElfLoader::add_search_path(const std::string& dir) {
    if (dir.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (std::find(search_paths_.begin(), search_paths_.end(), dir) == search_paths_.end()) {
        search_paths_.push_back(dir);
    }
}

void AArch64ElfLoader::clear_search_paths() {
    std::lock_guard<std::mutex> lock(mu_);
    search_paths_.clear();
}

const char* AArch64ElfLoader::take_dlerror() {
    if (!tl_a64_has_dlerror) return nullptr;
    tl_a64_has_dlerror = false;
    return tl_a64_dlerror.c_str();
}

size_t AArch64ElfLoader::loaded_module_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return modules_.size();
}


uint64_t AArch64ElfLoader::invoke_a64_ifunc_resolver(uint64_t resolver_pc) const {
    const uint64_t hwcap = Arm64Engine::instance().synthetic_hwcap();
    const uint64_t hwcap2 = Arm64Engine::instance().synthetic_hwcap2();
    A64IfuncArg arg{sizeof(A64IfuncArg), hwcap, hwcap2};
    return GuestThreadContext::current().invoke_u64(
        resolver_pc, hwcap | kIfuncArgHwcapBit, reinterpret_cast<uint64_t>(&arg));
}

void AArch64ElfLoader::rollback_batch_locked(LoadBatch* batch) {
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
}

void AArch64ElfLoader::collect_uninitialized_deps_locked(
    const std::shared_ptr<GuestModule>& root,
    std::vector<std::shared_ptr<GuestModule>>* out) const {
    std::unordered_set<const GuestModule*> visited;
    auto dfs = [&](auto& self, const std::shared_ptr<GuestModule>& m) -> void {
        if (!m || !visited.insert(m.get()).second) return;
        if (m->state == ModuleState::Ready || m->state == ModuleState::Failed ||
            m->state == ModuleState::Relocating) {
            return;
        }
        for (const auto& dep : m->dependencies) self(self, dep);
        out->push_back(m);
    };
    dfs(dfs, root);
}

std::shared_ptr<GuestModule> AArch64ElfLoader::load_library(const std::string& spec,
                                                            std::string* error,
                                                            bool global_scope, dl::Request* options) {
    dl::State::Guard use(linker_);
    const bool is_explicit_path =
        spec.find('/') != std::string::npos || spec.find("!/") != std::string::npos;

    dl::Request plain;
    auto& req = options ? *options : plain;

    // Fast path avoids the constructor gate for already published modules.
    if (!req.force && !req.from_fd()) {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto existing = dl::find_module(modules_, req.ns, spec)) {
            if (existing->state == ModuleState::Ready ||
                ((existing->state == ModuleState::Initializing ||
                  existing->state == ModuleState::Relocating) &&
                 existing->init_thread_id == std::this_thread::get_id())) {
                if (!options) linker_.pin(*existing, global_scope);
                return existing;
            }
        }
    }

    // Serialize slow-path mapping, IFUNC resolution, and constructor execution via recursive
    // load_gate_ (preventing premature publication of Relocating modules AND eliminating
    // cross-thread recursive dlopen A<->B deadlocks while allowing same-thread recursive dlopen).
    std::unique_lock<std::recursive_mutex> gate(load_gate_);

    std::shared_ptr<GuestModule> mod;
    LoadBatch batch;
    std::vector<std::shared_ptr<GuestModule>> to_init;

    {
        std::unique_lock<std::mutex> lock(mu_);
        std::string resolved;
        std::shared_ptr<GuestModule> existing;
        if (!dl::locate(req, spec, "", search_paths_, modules_, elf::kEmAArch64,
                        resolved, existing, error)) return nullptr;
        if (existing) {
            if (existing->state == ModuleState::Ready) {
                if (!options) linker_.pin(*existing, global_scope);
                return existing;
            }
            if ((existing->state == ModuleState::Initializing ||
                 existing->state == ModuleState::Relocating) &&
                existing->init_thread_id == std::this_thread::get_id()) {
                return existing;
            }
            mod = existing;
            collect_uninitialized_deps_locked(existing, &to_init);
        } else {
            const std::string pdir = parent_dir(resolved);
            if (!req.ns && !pdir.empty() &&
                std::find(search_paths_.begin(), search_paths_.end(), pdir) == search_paths_.end()) {
                search_paths_.push_back(pdir);
            }

            mod = map_and_relocate_locked(resolved, !is_explicit_path && !req.force,
                                          &batch, error, &req);
            if (!mod) {
                rollback_batch_locked(&batch);
                return nullptr;
            }
        }
    }

    // 1. Execute deferred AArch64 IFUNC resolvers UNLOCKED from mu_ (still under load_gate_ so
    //    no other thread can observe partially-relocated slots or start constructors early).
    if (!batch.created.empty()) {
        resolve_ifuncs_unlocked(batch.created);

        // 2. Apply final Host-NX + PT_GNU_RELRO protections before publication
        //    and transitioning Relocating -> Relocated. Roll back cleanly on any failure.
        std::unique_lock<std::mutex> lock(mu_);
        for (auto& m : batch.created) {
            if (!elf::protect_a64_image(m.get(), error)) {
                rollback_batch_locked(&batch);
                return nullptr;
            }
        }
        if (req.plan && !req.plan->finish(batch.created, error)) {
            rollback_batch_locked(&batch);
            return nullptr;
        }
        for (auto& m : batch.created) {
            linker_.publish(*m, mod);
            procfs::publish(m, "arm64");
            m->state = ModuleState::Relocated;
        }
        if (req.plan) req.plan->publish();
        collect_uninitialized_deps_locked(mod, &to_init);
    }

    // 3. Run .init / .init_array constructors UNLOCKED from mu_ (still under load_gate_).
    {
        artlet::startup::Span timing("guest_init_begin", "guest_init_end");
        run_constructors_unlocked(to_init);
    }
    if (!options) linker_.pin(*mod, global_scope);
    return mod;
}

std::shared_ptr<GuestModule> AArch64ElfLoader::map_and_relocate_locked(
    const std::string& resolved_spec,
    bool allow_soname_dedup,
    LoadBatch* batch,
    std::string* error, dl::Request* options) {
    elf::ElfSourceBlob blob;
    dl::Request plain;
    if (!(options ? *options : plain).read(resolved_spec, blob, error, elf::kEmAArch64)) {
        return nullptr;
    }

    auto& req = options ? *options : plain;
    const auto& canonical = blob.canonical_id;
    if (auto existing = dl::find_module(modules_, req.ns, canonical)) return existing;
    auto mod = std::make_shared<GuestModule>();
    mod->namespace_id = req.ns;
    mod->canonical_id = canonical;
    mod->source_kind = blob.source_kind;
    mod->source_path = blob.container_path;
    mod->source_offset = blob.data_offset;
    mod->container_dir = parent_dir(canonical);
    mod->init_thread_id = std::this_thread::get_id();

    if (!elf::map_a64_image(blob, mod.get(), error, req.plan.get())) {
        mod->state = ModuleState::Failed;
        return nullptr;
    }
    mod->state = ModuleState::Mapped;

    if (!elf::parse_a64_dynamic(mod.get(), error) || !dl::prepare_image(*mod, error)) {
        mod->state = ModuleState::Failed;
        return nullptr;
    }

    if (allow_soname_dedup && !mod->soname.empty()) {
        if (auto existing = dl::find_module(modules_, req.ns, mod->soname)) return existing;
    }

    if ((mod->dt_flags & elf::kDfStaticTls) != 0) {
        mod->state = ModuleState::Failed;
        if (error) {
            *error = mod->display_name() + ": DF_STATIC_TLS is not yet supported for AArch64 guest";
        }
        return nullptr;
    }

    if (mod->has_pt_tls) {
        mod->tls_module_id = GuestTlsRegistry::instance().register_module(
            mod->tls_image, mod->tls_filesz, mod->tls_memsz, mod->tls_align);
    }

    mod->state = ModuleState::Relocating;
    modules_.push_back(mod);
    batch->created.push_back(mod);

    for (const auto& dep_name : mod->needed_sonames) {
        if (AArch64AbiRegistry::instance().is_virtual_system_library(dep_name)) {
            continue;
        }
        std::shared_ptr<GuestModule> dep;
        dl::Request child = req.dependency();
        std::string path;
        if (!dl::locate(child, dep_name, mod->container_dir, search_paths_, modules_,
                        elf::kEmAArch64, path, dep, error)) return nullptr;
        if (!dep) dep = map_and_relocate_locked(path, true, batch, error, &child);
        if (!dep) return nullptr;
        mod->dependencies.push_back(std::move(dep));
    }

    if (!apply_a64_relocations_locked(mod.get(), error)) {
        return nullptr;
    }

    // Stay in ModuleState::Relocating until unlocked IFUNCs and final RELRO protections succeed!
    return mod;
}

bool AArch64ElfLoader::resolve_symbol_locked(const GuestModule& requester,
                                             const dl::Scope& scope,
                                             const char* sym_name,
                                             const char* sym_version,
                                             bool is_weak,
                                             ResolvedSym* out,
                                             std::string* error) const {
    *out = ResolvedSym{};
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

    ResolvedSym weak_cand{};
    bool has_weak = false;
    auto check_module = [&](const GuestModule* m) -> bool {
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
                weak_cand = ResolvedSym{r.address, r.raw_value, r.sym_type, m, true};
                has_weak = true;
            }
        }
        return false;
    };

    for (const auto* candidate : scope) if (check_module(candidate)) return true;

    auto abi = AArch64AbiRegistry::instance().resolve(sym_name, sym_version);
    if (abi.found) {
        out->address = abi.guest_address;
        out->raw_value = abi.guest_address;
        out->sym_type = abi.kind == AbiSymbolKind::Object ? elf::kSttObject : elf::kSttFunc;
        out->defining_module = nullptr;
        out->is_defined = true;
        return true;
    }

    if (has_weak) {
        *out = weak_cand;
        return true;
    }
    if (is_weak) {
        out->address = 0;
        out->is_defined = false;
        return true;
    }
    artlet::guest::compat::missing_import(requester.display_name(), sym_name);
    if (error) {
        *error = requester.display_name() + ": unresolved AArch64 symbol '" + sym_name + "'";
    }
    return false;
}

bool AArch64ElfLoader::apply_a64_relocations_locked(GuestModule* mod, std::string* error) {
    const auto scope = linker_.relocation_scope(*mod, modules_);
    return elf::relocate_a64(mod,
        [&](const char* name, const char* ver, bool weak, ResolvedSym* out) {
            if (!resolve_symbol_locked(*mod, scope, name, ver, weak, out, error)) return false;
            mod->record_provider(out->defining_module);
            return true;
        },
        [&](uint64_t* slot, uint64_t mod_id, uint64_t tls_off) {
            mod->tlsdesc_args.push_back(GuestTlsDescArg{mod_id, tls_off});
            auto* desc = reinterpret_cast<GuestTlsDesc*>(slot);
            desc->resolver_pc = StubArena::instance().tlsdesc_dynamic_pc();
            desc->arg = reinterpret_cast<uint64_t>(&mod->tlsdesc_args.back());
            return true;
        }, error);
}

void AArch64ElfLoader::resolve_ifuncs_unlocked(
    const std::vector<std::shared_ptr<GuestModule>>& mods) {
    for (const auto& mod : mods) {
        for (const auto& item : mod->pending_ifuncs) {
            if (!item.slot || item.resolver == 0) continue;
            uint64_t resolved = invoke_a64_ifunc_resolver(item.resolver);
            *item.slot = static_cast<uint64_t>(static_cast<int64_t>(resolved) + item.addend);
        }
        mod->pending_ifuncs.clear();
    }
}

void AArch64ElfLoader::run_constructors_unlocked(
    const std::vector<std::shared_ptr<GuestModule>>& init_order) {
    static char arg0[] = "artlet";
    static char* argv_buf[] = {arg0, nullptr};

    for (const auto& mod : init_order) {
        if (!mod) continue;
        {
            std::unique_lock<std::mutex> lock(mu_);
            while (mod->state == ModuleState::Initializing) {
                if (mod->init_thread_id == std::this_thread::get_id()) break;
                init_cv_.wait(lock);
            }
            if (mod->constructors_started || mod->state == ModuleState::Ready ||
                mod->state == ModuleState::Failed) {
                continue;
            }
            mod->constructors_started = true;
            mod->state = ModuleState::Initializing;
            mod->init_thread_id = std::this_thread::get_id();
        }

        auto& ctx = GuestThreadContext::current();
        if (mod->init_func != 0) {
            ctx.invoke_u64(mod->init_func, 1, reinterpret_cast<uint64_t>(argv_buf),
                           reinterpret_cast<uint64_t>(environ));
        }
        if (mod->init_array && mod->init_array_count > 0) {
            for (size_t i = 0; i < mod->init_array_count; ++i) {
                uintptr_t fn = mod->init_array[i];
                if (fn != 0 && fn != static_cast<uintptr_t>(-1)) {
                    ctx.invoke_u64(fn, 1, reinterpret_cast<uint64_t>(argv_buf),
                                   reinterpret_cast<uint64_t>(environ));
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            mod->constructors_done = true;
            linker_.initialized(*mod);
            mod->state = ModuleState::Ready;
        }
        init_cv_.notify_all();
    }
}

uint64_t AArch64ElfLoader::lookup_symbol(const std::shared_ptr<GuestModule>& mod,
                                         const char* name, const char* version) const {
    if (!mod || !name || name[0] == '\0') return 0;
    auto r = mod->lookup_defined_symbol(name, version, true);
    if (!r.found) return 0;
    if (r.sym_type == elf::kSttTls) {
        if (mod->tls_module_id == 0) return 0;
        return reinterpret_cast<uint64_t>(
            GuestTlsRegistry::instance().get_tls_addr(mod->tls_module_id, r.raw_value));
    }
    if (r.sym_type == elf::kSttGnuIfunc) {
        return invoke_a64_ifunc_resolver(r.address);
    }
    return r.address;
}

uint64_t AArch64ElfLoader::lookup_for_art(const GuestModule& module, const char* name) const {
    auto sym = dl::lookup_art_symbol(module, name);
    if (!sym.found) return 0;
    if (sym.sym_type == elf::kSttGnuIfunc) return invoke_a64_ifunc_resolver(sym.address);
    return sym.address;
}

void* AArch64ElfLoader::dlopen_guest(const char* filename, int flags, const dl::ExtInfo* ext, uintptr_t caller) {
    dl::State::Guard use(linker_);
    std::string err;
    dl::Request options;
    options.ns = linker_.caller_namespace(caller);
    if (!options.prepare(filename, flags, ext, elf::kEmAArch64, err)) {
        set_a64_dlerror(err);
        return nullptr;
    }
    if (!filename) return linker_.acquire(1, {}, options.ns);
    const auto req = options.key(filename);
    if (!options.from_fd() && AArch64AbiRegistry::instance().is_virtual_system_library(base_name(req)))
        return linker_.acquire(2, base_name(req));
    auto mod = load_library(req, &err, (flags & dl::global) != 0, &options);
    if (!mod) {
        if (std::getenv("ARTLET_TRACE_LINKER"))
            std::fprintf(stderr, "[dlopen] %s: %s\n", filename, err.c_str());
        set_a64_dlerror(err);
        return nullptr;
    }
    void* token = linker_.open(*mod, flags);
    if (!token) set_a64_dlerror("RTLD_NOLOAD: module not loaded");
    return token;
}

uint64_t AArch64ElfLoader::dlsym_guest(void* handle, const char* symbol, const char* version,
                                       uintptr_t caller) {
    dl::State::Guard use(linker_);
    if (!symbol || symbol[0] == '\0') {
        set_a64_dlerror("dlsym called with empty symbol");
        return 0;
    }
    dl::Handle ref;
    const bool next = handle == RTLD_NEXT;
    if (!next && !linker_.resolve(handle, ref)) {
        set_a64_dlerror("invalid or closed dlopen handle");
        return 0;
    }
    const uintptr_t hv = ref.target;
    if (!hv) ref.ns = linker_.caller_namespace(caller);
    handle = reinterpret_cast<void*>(hv);
    const bool abi_version = dl::matches_version(ref.library, symbol, version, true);
    if (handle == RTLD_DEFAULT || hv == 1 || hv == 2) {
        if (hv != 2) {
            dl::Modules snap;
            {
                std::lock_guard<std::mutex> lock(mu_);
                snap = linker_.default_scope(modules_, ref.ns, hv ? 0 : caller, next);
            }
            for (const auto& m : snap) {
                uint64_t addr = lookup_symbol(m, symbol, version);
                if (addr != 0) return addr;
            }
        }
        auto abi = AArch64AbiRegistry::instance().resolve(symbol);
        if (abi_version && abi.found) return abi.guest_address;
        set_a64_dlerror(std::string("AArch64 symbol not found: ") + symbol);
        return 0;
    }

    std::shared_ptr<GuestModule> target;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& m : modules_) {
            if (m.get() == handle) {
                target = m;
                break;
            }
        }
    }
    if (!target) {
        set_a64_dlerror("Invalid AArch64 dlopen handle");
        return 0;
    }

    std::vector<std::shared_ptr<GuestModule>> q{target};
    std::unordered_set<const GuestModule*> vis{target.get()};
    for (size_t i = 0; i < q.size(); ++i) {
        uint64_t addr = lookup_symbol(q[i], symbol, version);
        if (addr != 0) return addr;
        for (const auto& dep : q[i]->dependencies) {
            if (dep && vis.insert(dep.get()).second) q.push_back(dep);
        }
    }
    auto abi = AArch64AbiRegistry::instance().resolve(symbol);
    if (abi_version && abi.found) return abi.guest_address;
    set_a64_dlerror(std::string("AArch64 symbol '") + symbol + "' not found in " + target->display_name());
    return 0;
}

int AArch64ElfLoader::dlclose_guest(void* handle, uintptr_t caller) {
    if (linker_.close(handle, caller)) return 0;
    set_a64_dlerror("invalid or closed dlopen handle");
    return -1;
}

int AArch64ElfLoader::dladdr_guest(uint64_t addr, Dl_info* info) const {
    if (!addr || !info) return 0;
    std::memset(info, 0, sizeof(*info));
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& mod : modules_) {
        if (!mod || !mod->contains_address(static_cast<uintptr_t>(addr)) || !linker_.visible(*mod)) continue;
        auto sym = mod->symbolize(static_cast<uintptr_t>(addr));
        info->dli_fname = mod->guest_path.c_str();
        info->dli_fbase = reinterpret_cast<void*>(mod->map_start);
        if (!sym.symbol_name.empty()) {
            for (size_t i = 0; i < mod->sym_count_hint; ++i) {
                const auto& s = mod->symtab[i];
                if (s.st_shndx != elf::kShnUndef && s.st_name < mod->strsz &&
                    mod->load_bias + s.st_value == static_cast<uintptr_t>(addr) - sym.symbol_offset) {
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

int AArch64ElfLoader::dl_iterate_phdr_guest(uint64_t guest_cb_pc, uint64_t data) const {
    dl::State::Guard use(linker_);
    if (!guest_cb_pc) return 0;
    std::vector<std::shared_ptr<GuestModule>> snap;
    {
        std::lock_guard<std::mutex> lock(mu_);
        snap.reserve(modules_.size());
        for (const auto& mod : modules_) {
            if (mod && dl::enumerable(*mod) && linker_.visible(*mod)) {
                snap.push_back(mod);
            }
        }
    }
    auto& ctx = GuestThreadContext::current();
    const auto [adds, subs] = linker_.counts();
    for (const auto& mod : snap) {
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
        int rc = static_cast<int>(ctx.invoke_u64(
            guest_cb_pc, reinterpret_cast<uint64_t>(&info), sizeof(info), data));
        if (rc != 0) return rc;
    }
    return 0;
}

}  // namespace artlet::guest::translate
