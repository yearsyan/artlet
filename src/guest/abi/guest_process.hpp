#pragma once

#include "guest/abi/bionic_accounts.hpp"
#include "guest/compatibility.hpp"

namespace artlet::guest::process {

// Return Linux errno numbers on both hosts. A raw clone cannot set up a translated
// thread's TLS and stack. The supported thread API is the pthread_create bridge.
inline int clone_error(uint64_t flags) {
    constexpr unsigned vm = 0x100, sighand = 0x800, thread = 0x10000;
    if (!(flags & thread)) return EPERM;
    if ((flags & (vm | sighand)) != (vm | sighand)) return EINVAL;
    return 38;  // Linux ENOSYS
}

template<auto SetError, class Register>
void install(Register reg) {
    install_accounts<SetError>(reg);
    reg("clone", +[](uintptr_t entry, uintptr_t stack, int flags) {
        SetError(entry && stack ? clone_error(flags) : EINVAL);
        return -1;
    });
    // Bind the imports so optional crash reporters can initialize. Never forward
    // guest code pointers, argv, or environment data to a host process launcher.
#define BIONIC_FALLBACK(kind, name) \
    reg(#name, +[] { return compat::fallback<SetError, compat::Fallback::kind>(#name); })
    BIONIC_FALLBACK(Denied, fork);
    BIONIC_FALLBACK(Denied, vfork);
    BIONIC_FALLBACK(Denied, execl);
    BIONIC_FALLBACK(Denied, execle);
    BIONIC_FALLBACK(Denied, execlp);
    BIONIC_FALLBACK(Denied, execv);
    BIONIC_FALLBACK(Denied, execve);
    BIONIC_FALLBACK(Denied, execvp);
    BIONIC_FALLBACK(Denied, execvpe);
    BIONIC_FALLBACK(Denied, execveat);
    BIONIC_FALLBACK(Denied, fexecve);
#undef BIONIC_FALLBACK
}
}  // namespace artlet::guest::process
