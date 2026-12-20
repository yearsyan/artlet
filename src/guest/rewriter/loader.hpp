#pragma once

#include "guest/guest_module.hpp"
#include "guest/loader_config.hpp"

#include <dlfcn.h>

namespace artlet::guest::a64 {

class Loader {
public:
    static Loader& instance();
    static int dladdr_guest(const void* pc, Dl_info* info);
    static uintptr_t native_entry(const char*, const char*, std::string&);
    static uintptr_t call_native(uintptr_t, uintptr_t, uintptr_t, uintptr_t, std::string&);
    static uintptr_t call_native4(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, std::string&);
    void configure(const GuestLoaderConfig& config);
    bool is_supported_path(const char* spec);
    std::shared_ptr<GuestModule> load_for_art(const char* spec, int flags, uintptr_t ns = 0);
    void* lookup_for_art(const GuestModule& module, const char* name, const char* shorty = nullptr,
                         bool critical = false);
    bool provides_import(const char* name) const;
    bool contains_address(const void* method);
    void* trampoline_for_pointer(const void* method, const char* shorty, bool critical = false);
    const char* peek_last_error() const;
    std::string telemetry_json();
    std::string format_symbolized_pc(uintptr_t pc);
private:
    Loader() = default;
};

}  // namespace artlet::guest::a64
