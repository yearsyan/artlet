#include "guest/abi/bionic_system.hpp"
#include "guest/abi/bionic_pipe.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_timer.hpp"
#include "guest/proc_maps.hpp"

#include "platform/process_metrics.hpp"
#include "platform/virtual_files.hpp"
#include "platform/resource_limits.hpp"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <sched.h>
#include <unistd.h>

namespace artlet::guest::bionic_system {
namespace {
// The two LP64 Android ABIs have the same layouts, including padding.
struct SysInfo {
    int64_t uptime;
    uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
};
static_assert(sizeof(SysInfo) == 112 && offsetof(SysInfo, mem_unit) == 104);

constexpr char domain[] = "(none)";
struct UtsName {
    char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
};
static_assert(sizeof(UtsName) == 390);

struct PreserveErrno {
    int value = errno;
    ~PreserveErrno() { errno = value; }
};

long system_info(SysInfo* out) {
    if (!out) return -EFAULT;
    auto memory = metrics::memory();
    const auto& kb = memory.kb;
    *out = {};
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    out->uptime = now.tv_sec;
    double loads[3]{};
    int n = getloadavg(loads, 3);
    for (int i = 0; i < n; ++i) out->loads[i] = uint64_t(loads[i] * 65536);
    out->mem_unit = 1;
    out->totalram = kb[0] * 1024;
    out->freeram = kb[1] * 1024;
    out->bufferram = kb[2] * 1024;
    out->sharedram = kb[4] * 1024;
    out->totalswap = kb[8] * 1024;
    out->freeswap = kb[9] * 1024;
    out->procs = 1;
    return 0;
}

std::atomic<int> g_dumpable{1};
std::atomic<int> g_no_new_privs{0};
std::atomic<int> g_thp_disable{0};

bool valid_vma_anon_name(const char* name) {
    constexpr size_t kMaxLen = 80;
    for (size_t i = 0; i < kMaxLen; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (c == '\0') return true;
        if (c < 0x20 || c > 0x7e || c == '\\' || c == '`' || c == '$' || c == '[' || c == ']')
            return false;
    }
    return false;
}

// PR_SET_NAME truncates, whereas pthread_setname_np rejects overlong names.
// Keep both in the guest so a guest cannot rename the hosting worker.
long handle_prctl(int op, const uint64_t* args, bool arm64) {
    auto ptr = [&](unsigned i) {
        return reinterpret_cast<void*>(data_address(args[i], arm64));
    };
    switch (op) {
        case 3:  // PR_GET_DUMPABLE
            return g_dumpable.load(std::memory_order_relaxed);
        case 4:  // PR_SET_DUMPABLE
            if (args[1] != 0 && args[1] != 1) return -EINVAL;
            g_dumpable.store(static_cast<int>(args[1]), std::memory_order_relaxed);
            return 0;
        case 15:  // PR_SET_NAME
            return -threads::set_thread_name(0, static_cast<char*>(ptr(1)));
        case 16:  // PR_GET_NAME
            return -read_thread_name(0, static_cast<char*>(ptr(1)), 16);
        case 38:  // PR_SET_NO_NEW_PRIVS
            if (args[1] != 1) return -EINVAL;
            g_no_new_privs.store(1, std::memory_order_relaxed);
            return 0;
        case 39:  // PR_GET_NO_NEW_PRIVS
            return g_no_new_privs.load(std::memory_order_relaxed);
        case 41:  // PR_SET_THP_DISABLE
            g_thp_disable.store(args[1] != 0 ? 1 : 0, std::memory_order_relaxed);
            return 0;
        case 42:  // PR_GET_THP_DISABLE
            return g_thp_disable.load(std::memory_order_relaxed);
        case 0x53564d41: {  // PR_SET_VMA
            if (args[1] != 0) return -EINVAL;  // PR_SET_VMA_ANON_NAME
            const auto* name = static_cast<const char*>(ptr(4));
            if (name && !valid_vma_anon_name(name)) return -EINVAL;
            return procfs::set_anonymous_name(
                data_address(args[2], arm64), static_cast<size_t>(args[3]), name);
        }
        default:
            return -EINVAL;
    }
}

long scheduler(uint64_t op, int tid, int requested, void* out) {
    if (op == SetScheduler || op == SetParam) {
        if (!out) return -EFAULT;
        return -threads::set_scheduler(tid, requested, *static_cast<int*>(out));
    }
    int policy = 0;
    if (int error = threads::scheduler(tid, policy)) return -error;
    if (op == GetScheduler) return policy;
    if (!out) return -EFAULT;
    if (op == RoundRobinInterval) {
        // SCHED_OTHER has no round-robin quantum.
        *static_cast<timespec*>(out) = {};
        return 0;
    }
    *static_cast<int*>(out) = 0;  // GetParam, SCHED_OTHER
    return 0;
}

long config(int name) {
    // Bionic bits/sysconf.h values are not host enum values.
    switch (name) {
        case 0x27: case 0x28: return long(procfs::guest_page_size());
        case 0x60: case 0x61: return threads::cpu_count();
        case 0x62: case 0x63: {
            const auto memory = metrics::memory();
            const auto& kb = memory.kb;
            // bionic/libc/bionic/sysinfo.cpp counts free RAM plus buffers.
            return (name == 0x62 ? kb[0] : kb[1] + kb[2]) * 1024 / long(procfs::guest_page_size());
        }
        case 0x0000: return ::sysconf(_SC_ARG_MAX);
        case 0x0001: return ::sysconf(_SC_BC_BASE_MAX);
        case 0x0002: return ::sysconf(_SC_BC_DIM_MAX);
        case 0x0003: return ::sysconf(_SC_BC_SCALE_MAX);
        case 0x0004: return ::sysconf(_SC_BC_STRING_MAX);
        case 0x0005: {  // _SC_CHILD_MAX follows the guest RLIMIT_NPROC.
            resource_limits::Limit value{};
            resource_limits::update(0, 6, nullptr, &value);
            return long(value.soft);
        }
        case 0x0006: return ::sysconf(_SC_CLK_TCK);
        case 0x0007: return ::sysconf(_SC_COLL_WEIGHTS_MAX);
        case 0x0008: return ::sysconf(_SC_EXPR_NEST_MAX);
        case 0x0009: return ::sysconf(_SC_LINE_MAX);
        case 0x000a: return ::sysconf(_SC_NGROUPS_MAX);
        case 0x000b: return long(resource_limits::open_max());
        case 0x0017: return ::sysconf(_SC_JOB_CONTROL);
        case 0x0018: return ::sysconf(_SC_SAVED_IDS);
        case 0x0019: return ::sysconf(_SC_VERSION);
        case 0x001a: return ::sysconf(_SC_RE_DUP_MAX);
        case 0x001b: return ::sysconf(_SC_STREAM_MAX);
        case 0x001c: return ::sysconf(_SC_TZNAME_MAX);
        case 0x0025: return ::sysconf(_SC_ATEXIT_MAX);
        case 0x0026: return ::sysconf(_SC_IOV_MAX);
        case 0x003a: return ::sysconf(_SC_FSYNC);
        case 0x003b: return ::sysconf(_SC_MAPPED_FILES);
        case 0x003e: return ::sysconf(_SC_MEMORY_PROTECTION);
        case 0x0047: return ::sysconf(_SC_GETGR_R_SIZE_MAX);
        case 0x0048: return ::sysconf(_SC_GETPW_R_SIZE_MAX);
        case 0x0049: return ::sysconf(_SC_LOGIN_NAME_MAX);
        case 0x004a: return ::sysconf(_SC_THREAD_DESTRUCTOR_ITERATIONS);
        case 0x004b: return ::sysconf(_SC_THREAD_KEYS_MAX);
        case 0x004c: return ::sysconf(_SC_THREAD_STACK_MIN);
        case 0x004d: return ::sysconf(_SC_THREAD_THREADS_MAX);
        case 0x004e: return ::sysconf(_SC_TTY_NAME_MAX);
        case 0x004f: return ::sysconf(_SC_THREADS);
        case 0x0050: return ::sysconf(_SC_THREAD_ATTR_STACKADDR);
        case 0x0051: return ::sysconf(_SC_THREAD_ATTR_STACKSIZE);
        case 0x0055: return ::sysconf(_SC_THREAD_SAFE_FUNCTIONS);
        case 0x0064: return ::sysconf(_SC_MONOTONIC_CLOCK);
        case 0x006f: return ::sysconf(_SC_HOST_NAME_MAX);
        case 0x0079: return ::sysconf(_SC_SYMLOOP_MAX);
#ifdef __linux__
        case 0x008f: return ::sysconf(_SC_LEVEL1_ICACHE_SIZE);
        case 0x0090: return ::sysconf(_SC_LEVEL1_ICACHE_ASSOC);
        case 0x0091: return ::sysconf(_SC_LEVEL1_ICACHE_LINESIZE);
        case 0x0092: return ::sysconf(_SC_LEVEL1_DCACHE_SIZE);
        case 0x0093: return ::sysconf(_SC_LEVEL1_DCACHE_ASSOC);
        case 0x0094: return ::sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
        case 0x0095: return ::sysconf(_SC_LEVEL2_CACHE_SIZE);
        case 0x0096: return ::sysconf(_SC_LEVEL2_CACHE_ASSOC);
        case 0x0097: return ::sysconf(_SC_LEVEL2_CACHE_LINESIZE);
        case 0x0098: return ::sysconf(_SC_LEVEL3_CACHE_SIZE);
#endif
        default: errno = EINVAL; return -1;
    }
}
}  // namespace

int read_thread_name(int tid, char* buffer, size_t size) {
    if (size < 16) return ERANGE;
    if (!buffer) return EFAULT;
    std::string name;
    if (int error = threads::get_thread_name(tid, name)) return error;
    std::memset(buffer, 0, 16);
    std::memcpy(buffer, name.data(), name.size());
    return 0;
}

long sysconf_value(int name, int& error) {
    PreserveErrno save;
    errno = 0;
    long value = config(name);
    // A valid unlimited value is also -1, with errno unchanged.
    error = value < 0 && errno ? EINVAL : 0;
    return value;
}

long copy_name(bool use_domain, char* out, size_t n) {
    const char* name = use_domain ? domain : vfs::hostname;
    size_t len = std::strlen(name) + 1;
    if (n < len) return use_domain ? -EINVAL : -36;  // Linux ENAMETOOLONG
    if (!out) return -EFAULT;
    std::memcpy(out, name, len);
    return 0;
}

std::optional<long> dispatch(uint64_t nr, const uint64_t* args, bool arm64) {
    if (auto result = dispatch_session(nr, args, arm64)) return result;
#ifdef __linux__
    if (nr >= pipes::Vmsplice && nr <= pipes::Tee) return pipes::dispatch(nr, args, arm64);
#endif
    if (nr >= timers::Create && nr <= timers::Delete)
        return timers::dispatch(nr, args, arm64);
    if ((nr >= files::Set && nr <= files::FRemove) || nr == files::Statx || nr == files::Groups ||
        nr == files::MakeNodeAt || nr == files::SymlinkAt)
        return files::dispatch(nr, args, arm64, vfs::Source::Syscall);
    if (nr == GetLimit || nr == SetLimit || nr == ProcessLimit) {
        PreserveErrno save;
        if (!args) return -EFAULT;
        auto ptr = [&](unsigned i) {
            return reinterpret_cast<resource_limits::Limit*>(data_address(args[i], arm64));
        };
        if (nr == ProcessLimit)
            return resource_limits::update(int(args[0]), int(args[1]), ptr(2), ptr(3));
        if (!ptr(1)) return -EFAULT;
        return resource_limits::update(0, int(args[0]), nr == SetLimit ? ptr(1) : nullptr,
                                       nr == GetLimit ? ptr(1) : nullptr);
    }
    if ((nr < SetParam || nr > RoundRobinInterval) && nr != GetPriority && nr != SetPriority &&
        nr != Uname && nr != Prctl && nr != GetCpu && nr != Sysinfo) return std::nullopt;
    PreserveErrno save;
    if (nr == Yield) return sched_yield() ? -EINVAL : 0;
    if (!args) return -EFAULT;
    auto ptr = [&](unsigned i) {
        return reinterpret_cast<void*>(data_address(args[i], arm64));
    };
    int first = static_cast<int>(args[0]);
    switch (nr) {
        case Sysinfo: return system_info(static_cast<SysInfo*>(ptr(0)));
        case Uname: {
            auto* uts = static_cast<UtsName*>(ptr(0));
            if (!uts) return -EFAULT;
            *uts = {};
            std::strcpy(uts->sysname, "Linux");
            std::strcpy(uts->nodename, vfs::hostname);
            std::strcpy(uts->release, vfs::kernel_release);
            std::strcpy(uts->version, "#1 SMP PREEMPT Artlet");
            std::strcpy(uts->machine, arm64 ? "aarch64" : "x86_64");
            std::strcpy(uts->domainname, domain);
            return 0;
        }
        case Prctl: return handle_prctl(first, args, arm64);
        case GetPriority: case SetPriority: {
            if (first != 0) return -EINVAL;  // PRIO_PROCESS
            int tid = static_cast<int>(args[1]);
            if (nr == SetPriority)
                return -threads::set_thread_nice(tid, std::clamp(int(args[2]), -20, 19));
            int nice = 0;
            int error = threads::get_thread_nice(tid, nice);
            return error ? -error : 20 - nice;
        }
        case GetCpu:
            if (auto* cpu = static_cast<unsigned*>(ptr(0))) *cpu = threads::current_cpu();
            if (auto* node = static_cast<unsigned*>(ptr(1))) *node = 0;
            return 0;
        case SetAffinity: return -threads::set_affinity(first, ptr(2), args[1]);
        case GetAffinity: {
            threads::CpuMask mask;
            if (int error = threads::get_affinity(first, mask)) return -error;
            size_t bytes = mask.size() * sizeof(uint64_t);
            if (args[1] < bytes || args[1] % sizeof(uint64_t)) return -EINVAL;
            if (!ptr(2)) return -EFAULT;
            std::memcpy(ptr(2), mask.data(), bytes);
            return bytes;
        }
        case PriorityMin: case PriorityMax: return threads::priority_limit(first, nr == PriorityMax);
        case GetScheduler: return scheduler(nr, first, 0, nullptr);
        case SetScheduler: return scheduler(nr, first, int(args[1]), ptr(2));
        case GetParam: case SetParam: case RoundRobinInterval:
            return scheduler(nr, first, 0, ptr(1));
        default: return std::nullopt;
    }
}

}  // namespace artlet::guest::bionic_system
