#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "guest/elf/elf_format.hpp"
#include "platform/guest_memory.hpp"

namespace artlet::guest {

struct GuestTlsDescArg {
    uint64_t module_id = 0;
    uint64_t offset = 0;
};

enum class ModuleState {
    Discovered,
    Mapped,
    Relocating,
    Relocated,
    Initializing,
    Ready,
    Failed,
};

struct LoadRange {
    uintptr_t start = 0;
    uintptr_t end = 0;
    uint32_t elf_flags = 0;
    size_t region_offset = 0;
    size_t region_size = 0;
};

struct PendingIfunc {
    uint64_t* slot = nullptr;
    uintptr_t resolver = 0;
    int64_t addend = 0;
};

struct SymbolLookupResult {
    uintptr_t address = 0;
    uint64_t raw_value = 0;
    uint8_t sym_type = 0;
    bool found = false;
    bool is_weak = false;
    bool is_protected = false;
};

struct SymbolizeResult {
    bool found = false;
    std::string module_name;
    std::string canonical_id;
    std::string build_id;
    uintptr_t module_offset = 0;
    std::string symbol_name;
    uintptr_t symbol_offset = 0;
};

struct GuestModule {
    ModuleState state = ModuleState::Discovered;
    uintptr_t namespace_id = 0;
    uint64_t namespace_serial = 0;
    std::string canonical_id;
    std::string soname;
    std::string guest_path;  // stable spelling for dladdr and dl_iterate_phdr
    std::string source_path;
    uint64_t source_offset = 0;
    uintptr_t cfi_check = 0;
    std::string source_kind;       // "apk-entry" or "file"
    std::string container_dir;     // e.g. "app.apk!/lib/x86_64" or "/dir"
    std::string build_id;

    pal::GuestMemoryRegion memory;
    uintptr_t load_bias = 0;
    uintptr_t map_start = 0;
    uintptr_t map_end = 0;
    std::vector<LoadRange> load_ranges;

    // Stable copy of ELF64 program headers (for Guest dl_iterate_phdr).
    std::vector<elf::Elf64Phdr> phdrs;
    const elf::Elf64Phdr* mapped_phdrs = nullptr;
    uint16_t phnum = 0;

    // PT_DYNAMIC parsed pointers (valid in mapped memory).
    const elf::Elf64Dyn* dynamic = nullptr;
    size_t dynamic_count = 0;
    const char* strtab = nullptr;
    size_t strsz = 0;
    const elf::Elf64Sym* symtab = nullptr;
    size_t sym_count_hint = 0;
    const uint32_t* gnu_hash = nullptr;
    const uint32_t* sysv_hash = nullptr;

    // Symbol versioning tables.
    const uint16_t* versym = nullptr;
    const uint8_t* verdef = nullptr;
    uint32_t verdef_num = 0;
    const uint8_t* verneed = nullptr;
    uint32_t verneed_num = 0;

    // Relocations.
    const elf::Elf64Rela* rela = nullptr;
    size_t rela_count = 0;
    const elf::Elf64Rela* jmprel = nullptr;
    size_t jmprel_count = 0;
    const uint64_t* relr = nullptr;
    size_t relr_count = 0;
    const uint8_t* android_packed_rela = nullptr;
    size_t android_packed_rela_sz = 0;
    bool has_android_packed_rel = false;
    bool has_android_packed_rela = false;
    std::vector<PendingIfunc> pending_ifuncs;

    // Protections & special segments.
    bool has_relro = false;
    uintptr_t relro_vaddr = 0;
    size_t relro_memsz = 0;
    bool has_pt_tls = false;
    const void* tls_image = nullptr;
    size_t tls_filesz = 0;
    size_t tls_memsz = 0;
    size_t tls_align = 1;
    uint64_t tls_module_id = 0;
    // AArch64 TLSDESC slots point into the image's own stable storage.
    std::deque<GuestTlsDescArg> tlsdesc_args;
    uintptr_t eh_frame_hdr = 0;

    // Constructors / destructors.
    uintptr_t init_func = 0;
    const uintptr_t* init_array = nullptr;
    size_t init_array_count = 0;
    uintptr_t fini_func = 0;
    const uintptr_t* fini_array = nullptr;
    size_t fini_array_count = 0;

    uint64_t dt_flags = 0;
    uint64_t dt_flags_1 = 0;
    bool has_symbolic = false;
    bool constructors_started = false;
    bool constructors_done = false;
    uint64_t init_order = 0;
    std::thread::id init_thread_id{};

    std::vector<std::string> needed_sonames;
    std::vector<std::shared_ptr<GuestModule>> dependencies;
    // Interposed relocation targets outside DT_NEEDED keep their defining
    // image live, but do not broaden dlsym's handle lookup scope.
    std::vector<const GuestModule*> providers;
    void record_provider(const GuestModule* provider);

    // Only its address is used. Guest dlopen references are managed separately.
    std::byte art_handle{};

    // Telemetry counters.
    uint64_t relocations_applied = 0;
    bool has_jni_onload = false;
    bool is_go_runtime = false;

    bool contains_address(uintptr_t addr) const;
    std::string display_name() const;

    // Looks up an exported defined symbol in this module using GNU hash or SysV hash.
    // `wanted_version` may be empty to match default/unversioned definitions.
    SymbolLookupResult lookup_defined_symbol(const char* name,
                                             const char* wanted_version = nullptr,
                                             bool exact_version = false) const;

    // Resolves the required version string (if any) for an undefined symbol index in this module.
    const char* required_version_for_sym(uint32_t sym_index) const;

    // Resolves the defined version string (if any) for a defined symbol index in this module.
    const char* defined_version_for_sym(uint32_t sym_index) const;

    // Best-effort reverse lookup from runtime PC to nearest dynamic symbol.
    SymbolizeResult symbolize(uintptr_t pc) const;
};

bool extract_gnu_build_id(const std::vector<uint8_t>& blob,
                          const elf::Elf64Phdr& ph,
                          std::string* out_hex);

std::string module_telemetry(const std::vector<std::shared_ptr<GuestModule>>& modules,
                             const char* abi, const std::string& detail = {});

uint32_t elf_gnu_hash(const char* name);
uint32_t elf_sysv_hash(const char* name);

}  // namespace artlet::guest
