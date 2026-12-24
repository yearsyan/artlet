#include "guest/libdl.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

namespace artlet::guest::dl {

bool Request::prepare(const char* name, int flags, const ExtInfo* ext, uint16_t machine, std::string& error) {
    auto fail = [&](const char* message) { error = message; return false; };
    if (flags & ~(3 | global | no_load | nodelete)) return fail("invalid dlopen flags");
    only_loaded = flags & no_load;
    if (name && !*name) return fail("empty dlopen filename");
    if (!ext || !ext->flags) return true;
    if (ext->flags & ~ExtInfo::valid)
        return fail("unknown android_dlopen_ext flags");
    if ((ext->flags & ExtInfo::use_ns) && !namespace_id(ext->library_namespace, &ns))
        return fail("invalid linker namespace");
    if (ext->flags & ExtInfo::placement) {
        plan = std::make_shared<LoadPlan>();
        if (!plan->configure(*ext, error)) return false;
    }
    if ((ext->flags & ExtInfo::with_offset) && !(ext->flags & ExtInfo::use_fd))
        return fail("library_fd_offset requires ANDROID_DLEXT_USE_LIBRARY_FD");
    force = ext->flags & ExtInfo::force_load;
    if (force && (flags & no_load)) return fail("FORCE_LOAD conflicts with RTLD_NOLOAD");
    if (!(ext->flags & ExtInfo::use_fd)) return true;
    if (!name) return fail("android_dlopen_ext requires a library name for library_fd");
    return elf::read_elf_fd(ext->library_fd, (ext->flags & ExtInfo::with_offset) ? ext->library_fd_offset : 0,
                            &image, &error, machine);
}

bool Request::read(const std::string& spec, elf::ElfSourceBlob& blob, std::string* error, uint16_t machine) {
    if (from_fd()) blob = std::move(image);
    else if (!elf::read_elf_source(spec, &blob, error, machine)) return false;
    if (force) {
        static std::atomic<uint64_t> serial{0};
        blob.canonical_id += "#load-" + std::to_string(++serial);
    }
    return true;
}

void* State::acquire(uintptr_t target, std::string library, uintptr_t ns) {
    std::lock_guard lock(mu_);
    return acquire_locked(target, std::move(library), ns);
}

void* State::acquire_locked(uintptr_t target, std::string library, uintptr_t ns) {
    for (auto& [token, entry] : handles_) {
        if (entry.handle.target == target && entry.handle.library == library && entry.handle.ns == ns) {
            ++entry.refs;
            return reinterpret_cast<void*>(token);
        }
    }
    auto token = next_;
    next_ += 2;
    handles_.emplace(token, Entry{{target, std::move(library), ns}, 1});
    return reinterpret_cast<void*>(token);
}

// Breadth-first DT_NEEDED order, counting each dependency once across cycles and diamonds.
static Scope local_group(const GuestModule& module) {
    Scope queue{&module};
    std::unordered_set<const GuestModule*> seen{&module};
    for (size_t i = 0; i < queue.size(); ++i) {
        for (const auto& dep : queue[i]->dependencies)
            if (dep && seen.insert(dep.get()).second) queue.push_back(dep.get());
    }
    return queue;
}

SymbolLookupResult lookup_art_symbol(const GuestModule& module, const char* name) {
    auto result = module.lookup_defined_symbol(name);
    // A facade loaded by Java can export its Java_* methods through DT_NEEDED.
    // Keep lifecycle hooks local so a dependency's JNI_OnLoad is not run again
    // for each facade. Never search unrelated images or virtual system libs.
    if (result.found || !name || !std::string_view(name).starts_with("Java_") ||
        module.dependencies.empty()) return result;
    for (auto* dependency : local_group(module)) {
        if (dependency == &module || dependency->state == ModuleState::Failed) continue;
        auto candidate = dependency->lookup_defined_symbol(name);
        if (candidate.found && (candidate.sym_type == elf::kSttFunc ||
                                candidate.sym_type == elf::kSttGnuIfunc)) return candidate;
    }
    return {};
}

void State::expose(const GuestModule& module, int flags, Entry* entry) {
    auto queue = local_group(module);
    for (const auto* m : queue) {
        auto& image = images_.at(m);
        if (!image.visible) { image.visible = true; ++adds_; }
        if (flags & nodelete) image.resident = true;
        if ((flags & global) || (m->dt_flags_1 & elf::kDf1Global)) image.exported = true;
        image.managed = true;
    }
    if (entry && entry->refs == 1) ++images_.at(&module).references;
}

void* State::open(const GuestModule& module, int flags) {
    std::lock_guard lock(mu_);
    auto image = images_.find(&module);
    if (image == images_.end() || image->second.retiring ||
        ((flags & no_load) && !image->second.visible)) return nullptr;
    auto* token = acquire_locked(uintptr_t(&module), {});
    if (module.dt_flags_1 & elf::kDf1NoDelete) flags |= nodelete;
    expose(module, flags, &handles_.at(uintptr_t(token)));
    return token;
}

void State::pin(const GuestModule& module, bool global_scope) {
    std::lock_guard lock(mu_);
    if (images_.contains(&module)) expose(module, (global_scope ? global : 0) | nodelete, nullptr);
}

bool State::visible(const GuestModule& module, bool global_only) const {
    std::lock_guard lock(mu_);
    auto it = images_.find(&module);
    return it != images_.end() && it->second.visible && (!global_only || it->second.exported);
}

Scope State::relocation_scope(const GuestModule& requester,
                              const std::vector<std::shared_ptr<GuestModule>>& modules) const {
    // Snapshot once per relocation pass, not per symbol. The loader holds its
    // mapping lock, so unpublished modules belong to the current load group.
    Scope scope;
    std::unordered_set<const GuestModule*> seen;
    std::lock_guard lock(mu_);
    for (const auto& m : modules) {
        if (!m || m->state == ModuleState::Failed || !in_namespace(requester.namespace_id, *m)) continue;
        auto it = images_.find(m.get());
        if (it != images_.end() && !(it->second.visible && it->second.exported)) continue;
        if (seen.insert(m.get()).second) scope.push_back(m.get());
    }
    for (const auto* m : local_group(requester))
        if (seen.insert(m).second) scope.push_back(m);
    return scope;
}

// Bionic searches the namespace globals first, then the caller's own load
// group. RTLD_NEXT starts after the caller in each of those two orders.
Modules State::default_scope(const Modules& modules, uintptr_t ns, uintptr_t caller, bool next) const {
    std::lock_guard lock(mu_);
    Modules scope;
    std::shared_ptr<GuestModule> origin, root;
    bool skip = next;
    for (const auto& m : modules) {
        if (!m || !enumerable(*m)) continue;
        auto it = images_.find(m.get());
        if (it == images_.end() || !it->second.visible) continue;
        if (caller && m->contains_address(caller)) {
            origin = m;
            root = it->second.group_root.lock();
            if (skip) { skip = false; continue; }
        }
        if (!skip && it->second.exported && in_namespace(ns, *m)) scope.push_back(m);
    }
    if (!origin) return scope;
    // A separately retained dependency can outlive the library that loaded it.
    if (!root || !images_.contains(root.get()) || !images_.at(root.get()).visible) root = origin;
    Modules local{root};
    std::unordered_set<const GuestModule*> seen{root.get()};
    skip = next;
    for (size_t i = 0; i < local.size(); ++i) {
        auto m = local[i];
        if (skip) skip = m != origin;
        else if (enumerable(*m) && in_namespace(ns, *m)) scope.push_back(m);
        for (const auto& dep : m->dependencies)
            if (dep && seen.insert(dep.get()).second) local.push_back(dep);
    }
    return scope;
}

std::pair<uint64_t, uint64_t> State::counts() const {
    std::lock_guard lock(mu_);
    return {adds_, subs_};
}

bool State::resolve(void* token, Handle& result) const {
    if (!token) { result = {}; return true; }  // LP64 RTLD_DEFAULT
    std::lock_guard lock(mu_);
    auto it = handles_.find(uintptr_t(token));
    if (it == handles_.end()) return false;
    result = it->second.handle;
    return true;
}

bool prepare_image(GuestModule& module, std::string* error) {
    // Detect runtimes before publication, including recursive dlopen from
    // an initializer. JNI registrations and Go threads can outlive a handle.
    module.has_jni_onload = module.lookup_defined_symbol("JNI_OnLoad").found;
    module.is_go_runtime = module.lookup_defined_symbol("_rt0_amd64_android_lib").found ||
                           module.lookup_defined_symbol("_rt0_arm64_android_lib").found ||
                           module.lookup_defined_symbol("x_cgo_inittls").found ||
                           module.lookup_defined_symbol("runtime.tls_g").found;
    auto check = module.lookup_defined_symbol("__cfi_check");
    if (!check.found) return true;
    if (check.sym_type == elf::kSttFunc && !(check.address & 4095)) {
        for (const auto& segment : module.load_ranges) {
            if ((segment.elf_flags & elf::kPfX) && check.address >= segment.start && check.address < segment.end) {
                module.cfi_check = check.address;
                return true;
            }
        }
    }
    if (error) *error = "invalid __cfi_check: expected a 4 KiB aligned executable function";
    return false;
}

uintptr_t State::caller_namespace(uintptr_t pc) const {
    std::lock_guard lock(mu_);
    auto it = text_.upper_bound(pc);
    if (it != text_.begin()) {
        const auto& range = std::prev(it)->second;
        if (pc < range.end) return range.owner->namespace_id;
    }
    return anonymous_namespace();
}

void State::publish(GuestModule& module, const std::shared_ptr<GuestModule>& group_root) {
    std::lock_guard lock(mu_);
    stamp_namespace(module);
    auto [it, inserted] = images_.try_emplace(&module);
    if (inserted) {
        ++adds_;
        it->second.group_root = group_root;
    }
    it->second.resident |= (module.dt_flags_1 & elf::kDf1NoDelete) ||
                           module.is_go_runtime || module.has_jni_onload;
    instrumented_ |= module.cfi_check != 0;
    for (const auto& segment : module.load_ranges) {
        if (segment.elf_flags & elf::kPfX)
            text_[segment.start] = {segment.end, &module};
    }
}

void State::add_exec_range(const GuestModule& module, uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    std::lock_guard lock(mu_);
    if (!images_.contains(&module)) return;
    auto it = text_.lower_bound(start);
    if (it != text_.begin() && std::prev(it)->second.end > start) --it;
    while (it != text_.end() && it->first < end) {
        const uintptr_t r_start = it->first;
        const Range r = it->second;
        it = text_.erase(it);
        if (r_start < start) text_.emplace_hint(it, r_start, Range{start, r.owner});
        if (r.end > end) {
            it = text_.emplace_hint(it, end, Range{r.end, r.owner});
            break;
        }
    }
    text_[start] = {end, &module};
}

void State::remove_exec_range(uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    std::lock_guard lock(mu_);
    auto it = text_.lower_bound(start);
    if (it != text_.begin() && std::prev(it)->second.end > start) --it;
    while (it != text_.end() && it->first < end) {
        const uintptr_t r_start = it->first;
        const Range r = it->second;
        it = text_.erase(it);
        if (r_start < start) text_.emplace_hint(it, r_start, Range{start, r.owner});
        if (r.end > end) {
            it = text_.emplace_hint(it, end, Range{r.end, r.owner});
            break;
        }
    }
}

size_t State::shadow_size() const {
    // Logical size reported by LP64 Bionic (one 16-bit slot per 256 KiB).
    // Artlet represents the same address space by sparse executable ranges.
    std::lock_guard lock(mu_);
    return instrumented_ ? (UINT64_C(0xffffffffffff) >> 17) : 0;
}

uintptr_t State::check_for(uintptr_t pc) const {
    std::lock_guard lock(mu_);
    auto next = text_.upper_bound(pc);
    if (next == text_.begin()) invalid_target();
    const auto& range = std::prev(next)->second;
    if (pc >= range.end || !images_.contains(range.owner)) invalid_target();
    // As in Bionic, only a known uninstrumented image has no check callback.
    return range.owner->cfi_check;
}

[[noreturn]] void State::invalid_target() {
    std::fputs("[Artlet][CFI] Invalid guest call target\n", stderr);
    std::abort();
}

bool matches_version(std::string_view library, const char* symbol, const char* version, bool arm64) {
    if (!version) return true;
    if (!*version || !symbol || !*symbol || std::strchr(symbol, ' ')) return false;
    enum class Arch { both, aarch64, x86_64 };
    struct Group { std::string_view library, version; Arch arch; std::string_view names; };
    static constexpr Group groups[] = {
#include "guest/abi/libdl_versions.inc"
    };
    const std::string key = std::string(" ") + symbol + " ";
    for (const auto& group : groups) {
        if ((!library.empty() && library != group.library) || version != group.version) continue;
        if (group.arch != Arch::both && group.arch != (arm64 ? Arch::aarch64 : Arch::x86_64)) continue;
        if (group.names.find(key) != std::string_view::npos) return true;
    }
    return false;
}

bool enumerable(const GuestModule& m) {
    return !m.phdrs.empty() && (m.state == ModuleState::Ready || m.state == ModuleState::Initializing ||
                                m.state == ModuleState::Relocated);
}

}  // namespace artlet::guest::dl
