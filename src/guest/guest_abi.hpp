#pragma once

#include <cstdint>
#include <string>

namespace artlet::guest {
struct GuestModule;

struct GuestAbiConfig {
    uint32_t logical_uid = 10000;
    uint32_t android_api_level = 37;
    std::string runtime_pack_lib64;
};

// Explicit Bionic & Android NDK ABI export table.
// Never falls back unconditionally to host dlsym(RTLD_DEFAULT, ...).
class GuestAbi {
public:
    static GuestAbi& instance();

    void configure(const GuestAbiConfig& cfg);

    // Returns true for virtual Android system libraries provided directly by Artlet
    // (libc.so, libm.so, libdl.so, liblog.so, libz.so, libandroid.so, libjnigraphics.so,
    // libEGL.so, libGLESv2.so, libGLESv3.so, libvulkan.so).
    bool is_virtual_system_library(const std::string& soname) const;

    // Returns a distinct opaque handle sentinel (>= 2 && <= 16) for a virtual system library,
    // or nullptr if `soname` is not virtual.
    void* virtual_library_handle(const std::string& soname) const;
    bool is_virtual_library_handle(void* handle) const;

    // Resolves a symbol strictly within a specific virtual library handle's export surface.
    void* resolve_symbol_in_virtual_library(void* virtual_handle, const char* name) const;

    // Resolves a symbol strictly from the explicit Guest ABI export table.
    // Returns nullptr if unsupported (caller fails load deterministically before constructors).
    void* resolve_symbol(const char* name, const char* version = nullptr) const;

    // Runs registered Guest __cxa_atexit destructors for `dso_handle` (or all if nullptr).
    void run_cxa_finalize(void* dso_handle);
    void finalize_image(const GuestModule& module);

    uint32_t logical_uid() const { return cfg_.logical_uid; }
    uint32_t android_api_level() const { return cfg_.android_api_level; }

private:
    GuestAbi();
    void register_all_symbols();
    void ensure_host_pack_handles_locked() const;

    GuestAbiConfig cfg_;
};

}  // namespace artlet::guest
