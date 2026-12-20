#pragma once

#include "guest/guest_module.hpp"

#include <memory>
#include <string>
#include <vector>

namespace artlet::guest::dl {

using Modules = std::vector<std::shared_ptr<GuestModule>>;
struct Request;

// NativeBridge and the guest libdl_android entry points use the same opaque
// tokens. Namespace 0 is the launcher's default scope, never a guest pointer.
bool namespace_id(void* handle, uintptr_t* result);
void* exported_namespace(const char* name);
void* create_namespace(const char* name, const char* ld_path, const char* default_path,
                       uint64_t type, const char* permitted, void* parent, uintptr_t caller = 0);
bool link_namespaces(void* from, void* to, const char* sonames);
bool init_anonymous_namespace(const char* sonames, const char* paths);
uintptr_t anonymous_namespace();
void stamp_namespace(GuestModule& module);
bool in_namespace(uintptr_t ns, const GuestModule& module);
std::shared_ptr<GuestModule> find_module(const Modules& modules, uintptr_t ns, const std::string& name);
bool locate(Request& request, const std::string& name, const std::string& caller_dir,
            const std::vector<std::string>& defaults, const Modules& modules, uint16_t machine,
            std::string& path, std::shared_ptr<GuestModule>& loaded, std::string* error);

}  // namespace artlet::guest::dl
