#pragma once

#include <atomic>
#include <cerrno>
#include <cstdio>

namespace artlet::guest {

using GuestShellPopenFn = FILE* (*)(const char* command, const char* mode);
using GuestShellPcloseFn = int (*)(FILE* stream);
using GuestShellSystemFn = int (*)(const char* command);

// Process-global hook slots populated by artlet_nb_set_shell_hooks() so libartlet_nb
// stays decoupled from artlet_core while routing guest popen/pclose/system into
// Artlet's sandboxed VirtualShellHost (CallerRole::App, zero host fork()).
inline std::atomic<GuestShellPopenFn>& shell_popen_hook() {
    static std::atomic<GuestShellPopenFn> fn{nullptr};
    return fn;
}

inline std::atomic<GuestShellPcloseFn>& shell_pclose_hook() {
    static std::atomic<GuestShellPcloseFn> fn{nullptr};
    return fn;
}

inline std::atomic<GuestShellSystemFn>& shell_system_hook() {
    static std::atomic<GuestShellSystemFn> fn{nullptr};
    return fn;
}

inline void set_shell_hooks(GuestShellPopenFn popen_fn,
                            GuestShellPcloseFn pclose_fn,
                            GuestShellSystemFn system_fn) {
    shell_popen_hook().store(popen_fn, std::memory_order_release);
    shell_pclose_hook().store(pclose_fn, std::memory_order_release);
    shell_system_hook().store(system_fn, std::memory_order_release);
}

inline FILE* invoke_guest_popen(const char* command, const char* mode) {
    if (auto fn = shell_popen_hook().load(std::memory_order_acquire)) {
        return fn(command, mode);
    }
    errno = ENOSYS;
    return nullptr;
}

inline int invoke_guest_pclose(FILE* stream) {
    if (auto fn = shell_pclose_hook().load(std::memory_order_acquire)) {
        return fn(stream);
    }
    errno = ECHILD;
    return -1;
}

inline int invoke_guest_system(const char* command) {
    if (auto fn = shell_system_hook().load(std::memory_order_acquire)) {
        return fn(command);
    }
    if (!command) return 0;
    errno = ENOSYS;
    return -1;
}

}  // namespace artlet::guest
