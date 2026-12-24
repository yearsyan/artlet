#pragma once

#include <link.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "guest/elf/aarch64_image.hpp"
#include "guest/libdl.hpp"
#include "guest/translate/dynarmic_engine.hpp"

namespace artlet::guest::translate {

// Standalone EM_AARCH64 ELF64 dynamic loader backing Artlet's ARM64->x86_64 Dynarmic backend
// (and structured cleanly so macOS ARM64 can later reuse the ELF64 mapping/relocation core).
// Maps guest AArch64 code segments strictly Host-NX (PROT_READ), resolves deferred IFUNCs
// and .init_array constructors UNLOCKED via GuestThreadContext, and serves guest libdl /
// dl_iterate_phdr for unmodified NDK libc++_shared.so C++ exceptions.
class AArch64ElfLoader {
public:
    static AArch64ElfLoader& instance();

    void add_search_path(const std::string& dir);
    void clear_search_paths();

    // Loads an EM_AARCH64 ELF64 .so (from filesystem path or "app.apk!/lib/arm64-v8a/libfoo.so")
    // together with all non-virtual DT_NEEDED dependencies, runs deferred IFUNCs & constructors,
    // and returns the loaded module handle. `global_scope` controls RTLD_GLOBAL vs RTLD_LOCAL.
    std::shared_ptr<GuestModule> load_library(const std::string& spec,
                                              std::string* error = nullptr,
                                              bool global_scope = false, dl::Request* options = nullptr);

    // Looks up an exported symbol in a loaded module (materializing STT_GNU_IFUNC if needed).
    uint64_t lookup_symbol(const std::shared_ptr<GuestModule>& mod, const char* name,
                           const char* version = nullptr) const;
    uint64_t lookup_for_art(const GuestModule& module, const char* name) const;

    // Guest libdl entrypoints called from AArch64 guest code via AArch64AbiRegistry.
    void* dlopen_guest(const char* filename, int flags, const dl::ExtInfo* ext = nullptr,
                       uintptr_t caller = 0);
    uint64_t dlsym_guest(void* handle, const char* symbol, const char* version = nullptr,
                          uintptr_t caller = 0);
    dl::State& linker_state() { return linker_; }
    int dlclose_guest(void* handle, uintptr_t caller = 0);
    int dladdr_guest(uint64_t addr, Dl_info* info) const;
    int dl_iterate_phdr_guest(uint64_t guest_cb_pc, uint64_t data) const;

    const char* take_dlerror();
    size_t loaded_module_count() const;
    bool contains_address(const void* addr) const;
    std::string telemetry_json() const;

private:
    struct LoadBatch {
        std::vector<std::shared_ptr<GuestModule>> created;
    };

    using ResolvedSym = elf::A64Symbol;

    AArch64ElfLoader();
    void unload();


    std::shared_ptr<GuestModule> map_and_relocate_locked(const std::string& resolved_spec,
                                                         bool allow_soname_dedup,
                                                         LoadBatch* batch,
                                                         std::string* error, dl::Request* options = nullptr);
    void rollback_batch_locked(LoadBatch* batch);
    bool resolve_symbol_locked(const GuestModule& requester,
                               const dl::Scope& scope,
                               const char* sym_name,
                               const char* sym_version,
                               bool is_weak,
                               ResolvedSym* out,
                               std::string* error) const;
    bool apply_a64_relocations_locked(GuestModule* mod, std::string* error);
    void resolve_ifuncs_unlocked(const std::vector<std::shared_ptr<GuestModule>>& mods);
    void run_constructors_unlocked(const std::vector<std::shared_ptr<GuestModule>>& init_order);
    void collect_uninitialized_deps_locked(const std::shared_ptr<GuestModule>& root,
                                           std::vector<std::shared_ptr<GuestModule>>* out) const;
    uint64_t invoke_a64_ifunc_resolver(uint64_t resolver_pc) const;

    std::recursive_mutex load_gate_;
    mutable std::mutex mu_;
    mutable dl::State linker_;
    std::condition_variable init_cv_;
    std::vector<std::string> search_paths_;
    std::vector<std::shared_ptr<GuestModule>> modules_;
};

}  // namespace artlet::guest::translate
