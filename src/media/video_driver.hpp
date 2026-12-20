#pragma once

#include <dlfcn.h>

namespace artlet::media {

// Keep the native libraries resident for the lifetime of the dispatch tables.
// A missing library or entry point disables only the corresponding backend.
class Driver {
    void* handle_;
public:
    explicit Driver(const char* name) : handle_(dlopen(name, RTLD_LOCAL | RTLD_NOW)) {}
    ~Driver() { if (handle_) dlclose(handle_); }
    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;
    template<class F> bool get(F*& f, const char* name) const {
        f = handle_ ? reinterpret_cast<F*>(dlsym(handle_, name)) : nullptr;
        return f != nullptr;
    }
};

}  // namespace artlet::media
