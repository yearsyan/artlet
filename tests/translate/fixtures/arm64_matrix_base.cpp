#include "arm64_matrix_base.hpp"

#include <atomic>

namespace {

int g_base_ctor_order = 0;
std::atomic<int> g_global_order{0};
thread_local int tl_base_counter = 100;

__attribute__((constructor)) void base_init() {
    g_base_ctor_order = ++g_global_order;
}

}  // namespace

extern "C" {

__attribute__((visibility("default"))) void base_throw_derived(int code, int detail) {
    throw ArtletDerivedError("cross-dso-arm64", code, detail);
}

__attribute__((visibility("default"))) int base_tls_inc(int delta) {
    tl_base_counter += delta;
    return tl_base_counter;
}

__attribute__((visibility("default"))) int base_get_ctor_order() {
    return g_base_ctor_order;
}

}  // extern "C"
