#pragma once

#include "platform/thread_scheduling.hpp"

#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <pthread.h>
#include <type_traits>

namespace artlet::guest::bionic_system {

// Internal operation IDs use the Linux AArch64 syscall numbers. Native x86_64
// maps SYS_* explicitly. A missing operation belongs to the backend dispatcher.
enum Number : uint64_t {
    SetParam = 118, SetScheduler, GetScheduler, GetParam, SetAffinity, GetAffinity,
    Yield, PriorityMax, PriorityMin, RoundRobinInterval,
    SetPriority = 140, GetPriority,
    Uname = 160, GetLimit = 163, SetLimit, Prctl = 167, GetCpu = 168, Sysinfo = 179,
    ProcessLimit = 261,
};

std::optional<long> dispatch(uint64_t number, const uint64_t* args, bool arm64);
std::optional<long> dispatch_session(uint64_t number, const uint64_t* args, bool arm64);
long sysconf_value(int name, int& error);
long copy_name(bool domain, char* out, size_t size);
int read_thread_name(int tid, char* buffer, size_t size);

inline uintptr_t data_address(uintptr_t value, bool arm64) {
    return arm64 ? value & 0x00ffffffffffffffULL : value;
}

template<bool Arm64, auto SetError>
struct Api {
    // The ARM64 import trampoline exposes the full x0 result to its callers.
    // Sign-extend a valid nice of -1 as well as error returns.
    using PriorityResult = std::conditional_t<Arm64, int64_t, int>;

    template<class T>
    static T* untag(T* ptr) {
        return reinterpret_cast<T*>(data_address(reinterpret_cast<uintptr_t>(ptr), Arm64));
    }

    static long result(long rc) {
        if (rc >= 0) return rc;
        SetError(static_cast<int>(-rc));
        return -1;
    }

    template<Number Op, class... Args>
    static long call(Args... args) {
        const uint64_t regs[6] = {uint64_t(args)...};
        return result(*dispatch(Op, regs, Arm64));
    }

    static long sysconf(int key) {
        int error = 0;
        long value = sysconf_value(key, error);
        if (error) SetError(error);
        return value;
    }

    static int get_affinity(int tid, size_t size, void* mask) {
        long bytes = call<GetAffinity>(tid, size, mask);
        if (bytes < 0) return -1;
        // Bionic clears the tail. The kernel only writes and counts the prefix.
        std::memset(static_cast<char*>(untag(mask)) + bytes, 0, size - bytes);
        return 0;
    }

    template<class Add>
    static void install(Add add) {
        auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };
        reg("sysconf", &sysconf);
        auto get_limit = +[](int key, void* out) { return int(call<GetLimit>(key, out)); };
        auto set_limit = +[](int key, const void* in) { return int(call<SetLimit>(key, in)); };
        auto process_limit = +[](int pid, int key, const void* in, void* out) {
            return int(call<ProcessLimit>(pid, key, in, out));
        };
        reg("getrlimit", get_limit);
        reg("getrlimit64", get_limit);
        reg("setrlimit", set_limit);
        reg("setrlimit64", set_limit);
        reg("prlimit", process_limit);
        reg("prlimit64", process_limit);
        reg("get_nprocs", +[] { return int(threads::cpu_count()); });
        reg("get_nprocs_conf", +[] { return int(threads::cpu_count()); });
        reg("get_phys_pages", +[] { return sysconf(0x62); });
        reg("get_avphys_pages", +[] { return sysconf(0x63); });
        reg("sysinfo", +[](void* info) { return int(call<Sysinfo>(info)); });
        reg("uname", +[](void* uts) { return int(call<Uname>(uts)); });
        reg("gethostname", +[](char* out, size_t n) { return int(result(copy_name(false, untag(out), n))); });
        reg("getdomainname", +[](char* out, size_t n) { return int(result(copy_name(true, untag(out), n))); });
        reg("prctl", +[](int op, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
            return int(call<Prctl>(op, a2, a3, a4, a5));
        });
        reg("getpriority", +[](int which, int tid) -> PriorityResult {
            long encoded = call<GetPriority>(which, tid);
            return encoded < 0 ? -1 : int(20 - encoded);
        });
        reg("setpriority", +[](int which, int tid, int nice) -> PriorityResult {
            return call<SetPriority>(which, tid, nice);
        });
        reg("sched_getcpu", &threads::current_cpu);
        reg("sched_getaffinity", &get_affinity);
        reg("sched_setaffinity", +[](int tid, size_t n, const void* mask) {
            return int(call<SetAffinity>(tid, n, mask));
        });
        reg("sched_getscheduler", +[](int tid) { return int(call<GetScheduler>(tid)); });
        reg("sched_setscheduler", +[](int tid, int policy, const int* prio) {
            return int(call<SetScheduler>(tid, policy, prio));
        });
        reg("sched_getparam", +[](int tid, int* prio) { return int(call<GetParam>(tid, prio)); });
        reg("sched_setparam", +[](int tid, const int* prio) { return int(call<SetParam>(tid, prio)); });
        reg("sched_get_priority_min", +[](int policy) { return int(call<PriorityMin>(policy)); });
        reg("sched_get_priority_max", +[](int policy) { return int(call<PriorityMax>(policy)); });
        reg("sched_rr_get_interval", +[](int tid, void* ts) {
            return int(call<RoundRobinInterval>(tid, ts));
        });
        reg("sched_yield", +[] { return int(call<Yield>()); });
        reg("__sched_cpualloc", +[](size_t n) -> void* {
            if (n > SIZE_MAX - 63) { SetError(ENOMEM); return nullptr; }
            void* mask = std::calloc((n + 63) / 64, sizeof(uint64_t));
            if (!mask) SetError(ENOMEM);
            return mask;
        });
        reg("__sched_cpufree", +[](void* ptr) { std::free(untag(ptr)); });
        reg("__sched_cpucount", +[](size_t size, const unsigned char* mask) {
            mask = untag(mask);
            int count = 0;
            for (size_t i = 0; i < size; ++i) count += std::popcount(mask[i]);
            return count;
        });
    }
};

// pthread APIs return positive error numbers. A bionic sched_param is one int,
// even on Darwin where the native struct includes additional opaque fields.
template<bool Arm64, auto ThreadId, class Add>
void install_pthread_controls(Add add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };
    reg("pthread_getname_np", +[](pthread_t thread, char* out, size_t size) {
        return read_thread_name(ThreadId(thread), reinterpret_cast<char*>(
            data_address(uintptr_t(out), Arm64)), size);
    });
    reg("pthread_setname_np", +[](pthread_t thread, const char* name) {
        name = reinterpret_cast<const char*>(data_address(uintptr_t(name), Arm64));
        if (!name) return EFAULT;
        if (strnlen(name, 16) >= 16) return ERANGE;
        return threads::set_thread_name(ThreadId(thread), name);
    });
    reg("pthread_getschedparam", +[](pthread_t thread, int* policy, int* priority) {
        policy = reinterpret_cast<int*>(data_address(uintptr_t(policy), Arm64));
        priority = reinterpret_cast<int*>(data_address(uintptr_t(priority), Arm64));
        if (!policy || !priority) return EINVAL;
        int error = threads::scheduler(ThreadId(thread), *policy);
        if (!error) *priority = 0;
        return error;
    });
    reg("pthread_setschedparam", +[](pthread_t thread, int policy, const int* priority) {
        priority = reinterpret_cast<const int*>(data_address(uintptr_t(priority), Arm64));
        if (!priority) return EINVAL;
        return threads::set_scheduler(ThreadId(thread), policy, *priority);
    });
    reg("pthread_setschedprio", +[](pthread_t thread, int priority) {
        return threads::set_scheduler(ThreadId(thread), 0, priority);
    });
}

}  // namespace artlet::guest::bionic_system
