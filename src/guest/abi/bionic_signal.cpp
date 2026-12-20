#include "guest/abi/bionic_signal.hpp"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

namespace artlet::guest {

namespace {

// Verified exact Bionic LP64 x86_64 layouts (NDK r28b bits/signal_types.h).
using BionicSigset = uint64_t;

struct BionicSigaction {
    int32_t flags;
    int32_t _pad;
    union {
        void (*handler)(int);
        void (*sigaction_fn)(int, siginfo_t*, void*);
    };
    BionicSigset mask;
    void (*restorer)(void);
};

static_assert(sizeof(BionicSigset) == 8);
static_assert(sizeof(BionicSigaction) == 32);
static_assert(offsetof(BionicSigaction, flags) == 0);
static_assert(offsetof(BionicSigaction, handler) == 8);
static_assert(offsetof(BionicSigaction, mask) == 16);
static_assert(offsetof(BionicSigaction, restorer) == 24);

// Linux x86_64 SA_RESTORER bit (glibc injects its own restorer trampoline automatically).
constexpr uint32_t kLinuxSaRestorer = 0x04000000u;

using SigactionFn = int (*)(int, const struct sigaction*, struct sigaction*);
using SigprocmaskFn = int (*)(int, const sigset_t*, sigset_t*);

std::mutex g_sigchain_mu;
std::string g_pack_lib64;
void* g_libsigchain_handle = nullptr;
SigactionFn g_sigchain_sigaction = nullptr;
SigprocmaskFn g_sigchain_sigprocmask = nullptr;
bool g_sigchain_bound = false;

void ensure_sigchain_bound() {
    std::lock_guard<std::mutex> lock(g_sigchain_mu);
    if (g_sigchain_bound || g_pack_lib64.empty()) {
        return;
    }
    auto p = std::filesystem::path(g_pack_lib64) / "libsigchain.so";
    if (!std::filesystem::exists(p)) {
        return;
    }
    // Prefer RTLD_NOLOAD so we bind strictly to the exact libsigchain.so instance already loaded
    // by libart.so (containing ART's FaultManager special signal chain).
    void* h = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
    if (h) {
        g_libsigchain_handle = h;
        g_sigchain_sigaction = reinterpret_cast<SigactionFn>(::dlsym(h, "sigaction"));
        g_sigchain_sigprocmask = reinterpret_cast<SigprocmaskFn>(::dlsym(h, "sigprocmask"));
        if (g_sigchain_sigaction && g_sigchain_sigprocmask) {
            g_sigchain_bound = true;
        }
    }
}

void bionic_to_host_sigset(BionicSigset src, sigset_t* dst) {
    ::sigemptyset(dst);
    for (int sig = 1; sig <= 64; ++sig) {
        if ((src & (1ull << (sig - 1))) != 0) {
            ::sigaddset(dst, sig);
        }
    }
}

BionicSigset host_to_bionic_sigset(const sigset_t* src) {
    BionicSigset out = 0;
    for (int sig = 1; sig <= 64; ++sig) {
        if (::sigismember(src, sig) == 1) {
            out |= (1ull << (sig - 1));
        }
    }
    return out;
}

// Bionic 8-byte sigset_t manipulation functions (NEVER pass Bionic 8B ptr to glibc 128B funcs!)
extern "C" int bionic_sigemptyset(BionicSigset* set) {
    if (!set) {
        errno = EINVAL;
        return -1;
    }
    *set = 0;
    return 0;
}

extern "C" int bionic_sigfillset(BionicSigset* set) {
    if (!set) {
        errno = EINVAL;
        return -1;
    }
    *set = ~0ull;
    return 0;
}

extern "C" int bionic_sigaddset(BionicSigset* set, int signum) {
    if (!set || signum < 1 || signum > 64) {
        errno = EINVAL;
        return -1;
    }
    *set |= (1ull << (signum - 1));
    return 0;
}

extern "C" int bionic_sigdelset(BionicSigset* set, int signum) {
    if (!set || signum < 1 || signum > 64) {
        errno = EINVAL;
        return -1;
    }
    *set &= ~(1ull << (signum - 1));
    return 0;
}

extern "C" int bionic_sigismember(const BionicSigset* set, int signum) {
    if (!set || signum < 1 || signum > 64) {
        errno = EINVAL;
        return -1;
    }
    return ((*set & (1ull << (signum - 1))) != 0) ? 1 : 0;
}

extern "C" int bionic_sigaction(int signum,
                                const BionicSigaction* act,
                                BionicSigaction* oldact) {
    ensure_sigchain_bound();

    struct sigaction host_act{};
    struct sigaction host_old{};
    const struct sigaction* host_act_ptr = nullptr;
    struct sigaction* host_old_ptr = oldact ? &host_old : nullptr;

    if (act) {
        host_act.sa_flags = static_cast<int>(static_cast<uint32_t>(act->flags) & ~kLinuxSaRestorer);
        if ((act->flags & SA_SIGINFO) != 0) {
            host_act.sa_sigaction = act->sigaction_fn;
        } else {
            host_act.sa_handler = act->handler;
        }
        bionic_to_host_sigset(act->mask, &host_act.sa_mask);
        host_act.sa_restorer = nullptr;
        host_act_ptr = &host_act;
    }

    SigactionFn fn = g_sigchain_sigaction ? g_sigchain_sigaction : &::sigaction;
    int rc = fn(signum, host_act_ptr, host_old_ptr);
    if (rc == 0 && oldact) {
        std::memset(oldact, 0, sizeof(*oldact));
        oldact->flags = static_cast<int32_t>(
            static_cast<uint32_t>(host_old.sa_flags) & ~kLinuxSaRestorer);
        if ((host_old.sa_flags & SA_SIGINFO) != 0) {
            oldact->sigaction_fn = host_old.sa_sigaction;
        } else {
            oldact->handler = host_old.sa_handler;
        }
        oldact->mask = host_to_bionic_sigset(&host_old.sa_mask);
        oldact->restorer = nullptr;
    }
    return rc;
}

extern "C" void (*bionic_signal(int signum, void (*handler)(int)))(int) {
    BionicSigaction act{};
    BionicSigaction old{};
    act.handler = handler;
    act.flags = SA_RESTART;
    act.mask = 0;
    if (bionic_sigaction(signum, &act, &old) != 0) {
        return SIG_ERR;
    }
    return old.handler;
}

extern "C" int bionic_sigprocmask(int how, const BionicSigset* set, BionicSigset* oldset) {
    ensure_sigchain_bound();

    sigset_t host_set{};
    sigset_t host_old{};
    const sigset_t* host_set_ptr = nullptr;
    sigset_t* host_old_ptr = oldset ? &host_old : nullptr;

    if (set) {
        bionic_to_host_sigset(*set, &host_set);
        host_set_ptr = &host_set;
    }

    SigprocmaskFn fn = g_sigchain_sigprocmask ? g_sigchain_sigprocmask : &::sigprocmask;
    int rc = fn(how, host_set_ptr, host_old_ptr);
    if (rc == 0 && oldset) {
        *oldset = host_to_bionic_sigset(&host_old);
    }
    return rc;
}

extern "C" int bionic_pthread_sigmask(int how, const BionicSigset* set, BionicSigset* oldset) {
    // Route through libsigchain's sigprocmask (thread-local on Linux) so ART's claimed signals
    // (SIGSEGV implicit NPE check, etc.) stay unblocked, returning POSIX error number directly.
    int saved_errno = errno;
    int rc = bionic_sigprocmask(how, set, oldset);
    if (rc == 0) {
        errno = saved_errno;
        return 0;
    }
    int err = errno;
    errno = saved_errno;
    return err != 0 ? err : EINVAL;
}

}  // namespace

void configure_bionic_signal_chain(const std::string& runtime_pack_lib64) {
    std::lock_guard<std::mutex> lock(g_sigchain_mu);
    g_pack_lib64 = runtime_pack_lib64;
    g_sigchain_bound = false;
}

void register_bionic_signal_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto ptr) {
        add(name, reinterpret_cast<void*>(ptr));
    };

    reg("sigemptyset", &bionic_sigemptyset);
    reg("sigemptyset64", &bionic_sigemptyset);
    reg("sigfillset", &bionic_sigfillset);
    reg("sigfillset64", &bionic_sigfillset);
    reg("sigaddset", &bionic_sigaddset);
    reg("sigaddset64", &bionic_sigaddset);
    reg("sigdelset", &bionic_sigdelset);
    reg("sigdelset64", &bionic_sigdelset);
    reg("sigismember", &bionic_sigismember);
    reg("sigismember64", &bionic_sigismember);

    reg("sigaction", &bionic_sigaction);
    reg("sigaction64", &bionic_sigaction);
    reg("signal", &bionic_signal);
    reg("bsd_signal", &bionic_signal);
    reg("sigprocmask", &bionic_sigprocmask);
    reg("sigprocmask64", &bionic_sigprocmask);
    reg("pthread_sigmask", &bionic_pthread_sigmask);
    reg("pthread_sigmask64", &bionic_pthread_sigmask);

    auto timed_wait = +[](const BionicSigset* set, siginfo_t* info, const timespec* timeout) {
        if (!set) { errno = EINVAL; return -1; }
        sigset_t mask{};
        bionic_to_host_sigset(*set, &mask);
        return ::sigtimedwait(&mask, info, timeout);
    };
    auto wait_info = +[](const BionicSigset* set, siginfo_t* info) {
        if (!set) { errno = EINVAL; return -1; }
        sigset_t mask{};
        bionic_to_host_sigset(*set, &mask);
        return ::sigwaitinfo(&mask, info);
    };
    auto wait = +[](const BionicSigset* set, int* sig) {
        if (!set || !sig) return EINVAL;
        sigset_t mask{};
        bionic_to_host_sigset(*set, &mask);
        return ::sigwait(&mask, sig);
    };
    reg("sigtimedwait", timed_wait);
    reg("sigtimedwait64", timed_wait);
    reg("sigwaitinfo", wait_info);
    reg("sigwaitinfo64", wait_info);
    reg("sigwait", wait);
    reg("sigwait64", wait);

    reg("sigaltstack", &::sigaltstack);
    reg("raise", &::raise);
    reg("pthread_kill", &::pthread_kill);
}

}  // namespace artlet::guest
