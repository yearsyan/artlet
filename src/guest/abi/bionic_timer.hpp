#pragma once

#include <cstdint>

namespace artlet::guest::timers {
// Linux arm64 syscall numbers. Kernel timer IDs are int32_t, Bionic timer_t
// is pointer-sized and may describe a userspace SIGEV_THREAD dispatcher.
enum Operation : uint64_t {
    Create = 107,
    GetTime,
    GetOverrun,
    SetTime,
    Delete
};
using Invoke = void (*)(uintptr_t, uintptr_t);
long dispatch(
    uint64_t op, const uint64_t* args, bool arm64, bool raw = true, Invoke invoke = nullptr);

template <auto SetError, Invoke Call = nullptr>
struct Api {
    static int run(Operation op, uintptr_t a, uintptr_t b = 0, uintptr_t c = 0, uintptr_t d = 0) {
        const uint64_t args[]{a, b, c, d};
        long rc = dispatch(op, args, Call != nullptr, false, Call);
        if (rc >= 0) return int(rc);
        SetError(int(-rc));
        return -1;
    }

    template <class Add>
    static void install(Add add) {
        auto reg = [&](const char* name, auto fn) {
            add(name, reinterpret_cast<void*>(fn));
        };
        reg(
            "timer_create", +[](int clock, const void* event, uintptr_t* out) {
                return run(Create, clock, uintptr_t(event), uintptr_t(out));
            });
        reg(
            "timer_gettime",
            +[](uintptr_t id, void* out) { return run(GetTime, id, uintptr_t(out)); });
        reg(
            "timer_settime", +[](uintptr_t id, int flags, const void* spec, void* old) {
                return run(SetTime, id, flags, uintptr_t(spec), uintptr_t(old));
            });
        reg("timer_getoverrun", +[](uintptr_t id) { return run(GetOverrun, id); });
        reg("timer_delete", +[](uintptr_t id) { return run(Delete, id); });
    }
};
}  // namespace artlet::guest::timers
