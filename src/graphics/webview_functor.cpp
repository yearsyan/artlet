#include "graphics/webview_functor.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace artlet::gfx::webview {
namespace {
std::atomic<Factory> factory;
std::atomic<bool> guest_ready;
}

void configure(Factory fn) {
    factory.store(fn);
    if (!fn) guest_ready.store(false);
}

bool supported() {
    return factory.load() && guest_ready.load();
}

int functor(int id, uintptr_t callback, uintptr_t state, Invoke invoke) {
    const auto fn = factory.load();
    if (!fn) return 0;
    // The NDK library announces its v1 table before the first view attaches.
    // Zero creates a handle, positive IDs drop the provider's reference.
    if (id == -1) {
        guest_ready.store(true);
        return 1;
    }
    if (id < 0 || (!id && (!callback || !state || !invoke))) return 0;
    int result = fn(id, callback, state, invoke);
    const char* trace = std::getenv("ARTLET_TRACE_WEBVIEW");
    if (trace && !std::strcmp(trace, "1"))
        std::fprintf(stderr, "[DrawFunctor] %s id=%d\n", id ? "release" : "create", id ? id : result);
    return result;
}
}  // namespace artlet::gfx::webview
