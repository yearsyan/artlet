#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace artlet::platform {

// Process metadata shared between the APK bootstrap and Native Bridge.
__attribute__((visibility("default"))) void set_application_target_sdk(int sdk);
__attribute__((visibility("default"))) int application_target_sdk();

// Shared in-process Android SystemProperties mirror living in libartlet_gfx so
// artlet_core (art_vm.cpp, virtual_shell.cpp) and libartlet_nb (x86_64 / ARM64
// Dynarmic / macOS Rewriter) observe identical device identity properties
// without depending on libbase linkage.
__attribute__((visibility("default")))
void set_system_property(std::string_view key, std::string_view value);

// Copies the property value into out (NUL-terminated, at most cap-1 bytes) and returns
// the length copied, or 0 if not present.
__attribute__((visibility("default")))
int get_system_property(const char* key, char* out, size_t cap = 92);

// Returns a snapshot of all properties currently seeded in the process mirror.
__attribute__((visibility("default")))
std::vector<std::pair<std::string, std::string>> list_system_properties();

}  // namespace artlet::platform
