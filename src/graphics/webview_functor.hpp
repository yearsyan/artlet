#pragma once

#include "graphics/gfx_export.hpp"

#include <cstdint>

namespace artlet::gfx::webview {
// No guest function pointer is invoked by HWUI. The appropriate guest ABI
// decoder is selected once, when registering the platform drawing library.
using Invoke = void (*)(uintptr_t callback, uintptr_t state, int id, int event, const void* params);
using Factory = int (*)(int id, uintptr_t callback, uintptr_t state, Invoke invoke);

ARTLET_GFX_API void configure(Factory factory);
ARTLET_GFX_API bool supported();
ARTLET_GFX_API int functor(int id, uintptr_t callback, uintptr_t state, Invoke invoke);

// Each loader supplies a stateless dispatcher. Keep it with the functor so
// a callback on RenderThread always uses the ABI of the creating library.
template <typename Add, typename Dispatch>
void register_guest(const Add& add, Dispatch) {
    auto entry = +[](int id, uintptr_t callback, uintptr_t state) {
        return functor(id, callback, state, Dispatch{});
    };
    add("artlet_webview_functor_v1", reinterpret_cast<void*>(entry));
}
}  // namespace artlet::gfx::webview
