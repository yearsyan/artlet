#pragma once

#include <cstdint>
#include <string>

namespace artlet::guest { struct GuestModule; }
namespace artlet::guest::translate {

enum class AbiSymbolKind {
    Function,
    Object,
};

struct AbiSymbolResolution {
    bool found = false;
    AbiSymbolKind kind = AbiSymbolKind::Function;
    // For Function: synthetic AArch64 SVC stub PC in StubArena.
    // For Object: real host data address accessible via fastmem.
    uint64_t guest_address = 0;
};

// Typed AArch64 Bionic / NDK / POSIX / libm / libdl ABI table for translated ARM64 libraries.
// Explicitly distinguishes callable functions (mapped to AArch64 SVC stubs) from data objects
// (__sF, stdin, stdout, stderr, environ) and handles AArch64-specific ABI differences (va_list,
// struct stat, jmp_buf, getauxval, pthread_create, qsort, __cxa_atexit, dl_iterate_phdr).
class AArch64AbiRegistry {
public:
    static AArch64AbiRegistry& instance();

    bool is_virtual_system_library(const std::string& soname) const;
    AbiSymbolResolution resolve(const char* name, const char* version = nullptr) const;

    // Runs registered AArch64 __cxa_atexit destructors for `dso_handle` (or all if 0).
    void run_cxa_finalize(uint64_t dso_handle);
    void finalize_image(const GuestModule& module);

    size_t symbol_count() const;

private:
    AArch64AbiRegistry();
    void register_all();
};

}  // namespace artlet::guest::translate
