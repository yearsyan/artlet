#pragma once

#include <cstdint>
#include <cstdlib>
#include <dlfcn.h>

namespace artlet::guest::trace {
using Lookup = int (*)(const void*, Dl_info*);

// Each backend supplies the architectural state of the interrupted Guest,
// never the stack of the JIT dispatcher or the host callback.
struct Stack {
    uintptr_t sp, top, fp, lr;
    unsigned call_bytes;
};
int capture(void** buffer, int count, Stack stack, Lookup lookup);
char** symbols(void* const* buffer, int count, Lookup lookup);
void print(void* const* buffer, int count, int fd, Lookup lookup);
void report(void* const* buffer, int count, Lookup lookup);
#ifdef __linux__
int native_capture(void** buffer, int count, Lookup lookup, const void* current);
template <Lookup Resolve>
__attribute__((noinline)) int native_entry(void** buffer, int count) {
    return native_capture(buffer, count, Resolve, __builtin_frame_address(0));
}
template <Lookup Resolve>
[[noreturn]] __attribute__((noinline)) void native_abort() {
    void* frames[32];
    int n = native_capture(frames, 32, Resolve, __builtin_frame_address(0));
    report(frames, n, Resolve);
    std::abort();
}
#endif

template <Lookup Resolve, class Add>
void install(Add add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg(
        "backtrace_symbols",
        +[](void* const* buffer, int n) { return symbols(buffer, n, Resolve); });
    reg(
        "backtrace_symbols_fd",
        +[](void* const* buffer, int n, int fd) { print(buffer, n, fd, Resolve); });
}
}  // namespace artlet::guest::trace
