#pragma once

#include <dlfcn.h>
#include <link.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "guest/guest_abi.hpp"
#include "guest/loader_config.hpp"
#include "guest/guest_module.hpp"
#include "guest/libdl.hpp"

namespace artlet::guest {

// Process-scoped C++20 Android ELF64 dynamic loader backing Artlet's NativeBridge v9 adapter.
class GuestLoader {
public:
    static GuestLoader& instance();

    void configure(const GuestLoaderConfig& cfg);
    void add_search_path(const std::string& path);

    // ART NativeBridge entrypoints.
    bool is_supported_path(const char* libpath) const;
    std::shared_ptr<GuestModule> load_for_art(const char* libpath, int flags, uintptr_t ns = 0);
    void* lookup_for_art(const GuestModule& module, const char* symbol_name);
    bool contains_address(const void* addr) const;
    bool is_go_runtime_pc(const void* addr) const;

    // Guest libdl.so entrypoints (called by Guest code via GuestAbi).
    void* dlopen_guest(const char* filename, int flags, const dl::ExtInfo* ext = nullptr,
                       uintptr_t caller = 0);
    void* dlsym_guest(void* handle, const char* symbol, const void* caller_pc = nullptr,
                      const char* version = nullptr);
    const dl::State& linker_state() const { return linker_; }
    int dlclose_guest(void* handle, uintptr_t caller = 0);
    int dladdr_guest(const void* addr, Dl_info* info) const;
    int dl_iterate_phdr_guest(int (*cb)(struct dl_phdr_info*, size_t, void*), void* data) const;

    // Thread-local error reporting.
    const char* peek_last_error() const;
    const char* take_dlerror();

    // Crash/diagnostic symbolizer & telemetry / GDB debug manifest.
    SymbolizeResult symbolize_pc(uintptr_t pc) const;
    std::string format_symbolized_pc(uintptr_t pc) const;
    std::string telemetry_json() const;

private:
    struct LoadBatch {
        std::vector<std::shared_ptr<GuestModule>> created;
        std::vector<std::shared_ptr<GuestModule>> init_order;
    };

    struct ResolvedSymbol {
        uintptr_t address = 0;
        uint64_t raw_value = 0;
        uint8_t sym_type = 0;
        const GuestModule* defining_module = nullptr;
        bool is_defined = false;
    };

    GuestLoader();
    void unload();

    std::shared_ptr<GuestModule> load_module_internal(const std::string& request,
                                                      const std::string& caller_dir,
                                                      std::string* error, dl::Request* options = nullptr);
    std::shared_ptr<GuestModule> map_and_relocate_locked(const std::string& resolved_spec,
                                                         LoadBatch* batch,
                                                         std::string* error, dl::Request* options = nullptr);
    void rollback_batch_locked(LoadBatch* batch);
    void collect_uninitialized_deps_locked(const std::shared_ptr<GuestModule>& root,
                                           std::vector<std::shared_ptr<GuestModule>>* out) const;
    bool map_elf_segments(const std::vector<uint8_t>& blob, GuestModule* mod, std::string* error,
                          dl::LoadPlan* plan);
    bool parse_dynamic_section(GuestModule* mod, std::string* error);
    bool apply_relocations_locked(GuestModule* mod, std::string* error);
    bool apply_code_protections(GuestModule* mod, std::string* error);
    bool resolve_pending_ifuncs(GuestModule* mod, std::string* error);
    bool apply_relro_protection(GuestModule* mod, std::string* error);
    void run_constructors_unlocked(const std::vector<std::shared_ptr<GuestModule>>& init_order);

    bool resolve_library_spec_locked(const std::string& request,
                                     const std::string& caller_dir,
                                     std::string* out_spec) const;
    bool resolve_symbol_for_reloc_locked(const GuestModule& requester,
                                         const dl::Scope& scope,
                                         const char* sym_name,
                                         const char* sym_version,
                                         bool is_weak,
                                         ResolvedSymbol* out,
                                         std::string* error) const;

    void set_last_error(const std::string& err);

    mutable std::mutex mu_;
    std::condition_variable init_cv_;
    GuestLoaderConfig cfg_;
    mutable dl::State linker_;

    std::vector<std::shared_ptr<GuestModule>> modules_;
};

}  // namespace artlet::guest
