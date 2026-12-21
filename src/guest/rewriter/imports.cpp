#include "guest/proc_maps.hpp"
#include "guest/rewriter/imports.hpp"
#include "guest/rewriter/platform.hpp"
#include "platform/resource_limits.hpp"
#include "platform/shared_region.hpp"
#include "guest/abi/bionic_mutex.hpp"
#include "guest/abi/guest_process.hpp"
#include "guest/abi/bionic_system.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_iconv.hpp"
#include "guest/abi/bionic_timer.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/abi/bionic_walk.hpp"
#include "guest/abi/bionic_netdb.hpp"
#include "guest/rewriter/loader.hpp"
#include "guest/translate/aapcs64.hpp"

#include <mach/mach.h>
#include <pthread.h>
#include <regex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <time.h>

namespace artlet::guest::a64 {
thread_local int guest_errno;
namespace {
std::atomic<uint32_t> logical_uid_value{10000};
std::mutex mappings_mu;
std::map<uintptr_t, size_t> mappings;
// Dynamically mapped/protected executable guest code ranges (e.g. V8 CodeRange,
// Dart FFI trampolines) registered with the rewriter. Supports partial and
// superset splits across mprotect/munmap/MAP_FIXED transitions.
std::map<uintptr_t, size_t> pinned;
bool intersects_code(uintptr_t start, size_t length) {
    if (length > UINTPTR_MAX-start) return true;
    auto next = pinned.lower_bound(start+length);
    if (next == pinned.begin()) return false;
    const auto [base, bytes] = *std::prev(next);
    return base+bytes > start;
}

bool unpin_code(Rewriter& engine, uintptr_t start, size_t length) {
    if (!length || start > UINTPTR_MAX - length) return false;
    const uintptr_t end = start + length;
    auto it = pinned.lower_bound(start);
    if (it != pinned.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second > start) it = prev;
    }
    bool changed = false;
    while (it != pinned.end() && it->first < end) {
        const uintptr_t p_start = it->first;
        const uintptr_t p_end = p_start + it->second;
        it = pinned.erase(it);
        if (p_start < start) {
            pinned.emplace_hint(it, p_start, start - p_start);
        }
        if (p_end > end) {
            it = pinned.emplace_hint(it, end, p_end - end);
            changed = true;
            break;
        }
        changed = true;
    }
    if (changed) {
        engine.remove_code(start, end);
    }
    return changed;
}

bool pin_code(Rewriter& engine, uintptr_t start, size_t length) {
    if (!length || start > UINTPTR_MAX - length) return false;
    unpin_code(engine, start, length);
    std::string why;
    if (!engine.add_code({reinterpret_cast<const std::byte*>(start), length}, why)) {
        return false;
    }
    pinned.emplace(start, length);
    return true;
}

bool regular_file(int fd) {
    struct stat st{};
    return fd > STDERR_FILENO && fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
}

// Use host pages for guest data. Dart reserves a large PROT_NONE region,
// trims the alignment slack at both ends, then commits individual subranges.
// Only a range we own can be replaced with MAP_FIXED or have its rights changed.
size_t rounded(size_t length) {
    const size_t mask = getpagesize()-1;
    return length > SIZE_MAX-mask ? 0 : (length+mask) & ~mask;
}

auto owned(uintptr_t start, size_t length) {
    auto it = mappings.upper_bound(start);
    if (it == mappings.begin() || !length || start % getpagesize() || start > UINTPTR_MAX-length)
        return mappings.end();
    --it;
    return it->first+it->second >= start+length ? it : mappings.end();
}

bool map_data(Rewriter& engine, Registers& r, std::string&) {
    constexpr unsigned kShared = 1, kPrivate = 2, kFixed = 16, kAnon = 0x20;
    constexpr unsigned kNoReserve = 0x4000, kPopulate = 0x8000;
    const size_t size = rounded(r.x[1]);
    const unsigned prot = unsigned(r.x[2]);
    const unsigned flags = unsigned(r.x[3]) & ~(kPopulate | kNoReserve | kFixed);
    const bool fixed = r.x[3] & kFixed;
    const bool anonymous = flags == (kPrivate | kAnon);
    const bool exec = (prot & PROT_EXEC) != 0;
    const int fd = anonymous ? -1 : int(r.x[4]);
    auto fail = [&](int code) {
        std::fprintf(stderr, "[io] mmap %llx %llx prot=%llx flags=%llx fd=%d error=%d\n",
                     r.x[0],r.x[1],r.x[2],r.x[3],fd,code);
        guest_errno = code;
        r.x[0] = UINT64_MAX;
        return true;
    };
    if (!size || (prot & ~7u) || (anonymous && r.x[5]) ||
        (!anonymous && flags != kShared && flags != kPrivate)) return fail(EINVAL);
    if (!anonymous && !regular_file(fd)) return fail(EBADF);
    if (!anonymous) {
        if (int error = shared::check(fd, int(prot), int64_t(r.x[5]), int64_t(r.x[1])))
            return fail(error);
    }
    int mode = anonymous ? MAP_ANON | MAP_PRIVATE :
               flags == kShared ? MAP_SHARED : MAP_PRIVATE;
    // Never put PROT_EXEC on a guest mapping. Keep executable guest pages readable
    // (and writable when requested) on the host, and translate them via the rewriter.
    const int host_prot = int(prot & ~unsigned(PROT_EXEC)) | (exec ? PROT_READ : 0);
    std::lock_guard lock(mappings_mu);
    std::lock_guard vm_lock(procfs::mapping_mutex());
    if (fixed) {
        if (!procfs::mutable_range(reinterpret_cast<void*>(r.x[0]), size)) return fail(EACCES);
        if (owned(r.x[0], size) == mappings.end()) return fail(EINVAL);
        mode |= MAP_FIXED;
        if (intersects_code(r.x[0], size)) {
            unpin_code(engine, r.x[0], size);
        }
    }
    auto* p = mmap(reinterpret_cast<void*>(r.x[0]), size, host_prot, mode, fd, off_t(r.x[5]));
    if (p == MAP_FAILED) return fail(errno);
    if (exec) {
        if (!pin_code(engine, reinterpret_cast<uintptr_t>(p), size)) {
            if (!fixed) munmap(p, size);
            return fail(EACCES);
        }
    }
    r.x[0] = reinterpret_cast<uintptr_t>(p);
    if (!fixed) mappings.emplace(r.x[0], size);
    procfs::mapped(p, size, int(prot), mode, fd, off_t(r.x[5]));
    return true;
}

bool unmap_data(Rewriter& engine, Registers& r, std::string&) {
    std::lock_guard lock(mappings_mu);
    std::lock_guard vm_lock(procfs::mapping_mutex());
    const size_t size = rounded(r.x[1]);
    auto it = owned(r.x[0], size);
    if (it == mappings.end() ||
        !procfs::mutable_range(reinterpret_cast<void*>(r.x[0]), size)) {
        guest_errno = EINVAL;
        r.x[0] = UINT64_MAX;
        return true;
    }
    if (intersects_code(r.x[0], size)) {
        unpin_code(engine, r.x[0], size);
    }
    if (munmap(reinterpret_cast<void*>(r.x[0]), size) != 0) {
        guest_errno = EINVAL;
        r.x[0] = UINT64_MAX;
    } else {
        procfs::unmapped(reinterpret_cast<void*>(r.x[0]), size);
        const auto [base, length] = *it;
        mappings.erase(it);
        if (base < r.x[0]) mappings.emplace(base, r.x[0]-base);
        const auto next = r.x[0] + size;
        if (base+length > next) mappings.emplace(next,base+length-next);
        r.x[0] = 0;
    }
    return true;
}

bool protect_data(Rewriter& engine, Registers& r, bool advice) {
    std::lock_guard lock(mappings_mu);
    std::lock_guard vm_lock(procfs::mapping_mutex());
    auto* addr = reinterpret_cast<void*>(r.x[0]);
    const auto size = rounded(r.x[1]);
    const int op = int(r.x[2]);
    auto fail = [&](int code) { guest_errno = code; r.x[0] = -1; return true; };
    if (owned(r.x[0], size) == mappings.end()) return fail(EINVAL);
    if (!procfs::mutable_range(addr, size)) return fail(EACCES);
    if (advice) {
        int host_op = op;
        if (op == 8) {  // Linux MADV_FREE (8) -> Darwin MADV_FREE (5)
            host_op = MADV_FREE;
        } else if (op < 0 || op > 4) {
            return fail(EINVAL);
        }
        if (madvise(addr, size, host_op) != 0) return fail(errno);
        r.x[0] = 0;
        return true;
    }
    if (op & ~7) return fail(EINVAL);
    const bool exec = (op & PROT_EXEC) != 0;
    if (exec) {
        // Never put PROT_EXEC on a guest mapping. Register the original
        // addresses with the same decoder and return cache used for DSOs.
        const int host_prot = (op & ~PROT_EXEC) | PROT_READ;
        if (mprotect(addr, size, host_prot)) return fail(errno);
        if (!pin_code(engine, r.x[0], size)) return fail(EACCES);
        procfs::protected_range(addr, size, op);
        r.x[0] = 0;
        return true;
    }
    if (intersects_code(r.x[0], size)) {
        unpin_code(engine, r.x[0], size);
    }
    if (mprotect(addr, size, op)) return fail(errno);
    procfs::protected_range(addr, size, op);
    r.x[0] = 0;
    return true;
}

template<int (*Fn)(void*)>
bool mutex_op(Registers& r, std::string&) {
    r.x[0] = Fn(reinterpret_cast<void*>(r.x[0]));
    return true;
}
}  // namespace

void set_rewriter_logical_uid(uint32_t uid) {
    logical_uid_value.store(uid, std::memory_order_relaxed);
}

uint32_t rewriter_logical_uid() {
    return logical_uid_value.load(std::memory_order_relaxed);
}

int64_t vm_syscall(Rewriter& engine, uint64_t number, const uint64_t* args) {
    Registers r{};
    std::string err;
    const int saved = guest_errno;
    guest_errno = 0;
    switch (number) {
        case 222: // mmap
            std::copy_n(args, 6, r.x);
            map_data(engine, r, err);
            break;
        case 215: // munmap
            std::copy_n(args, 2, r.x);
            unmap_data(engine, r, err);
            break;
        case 226: // mprotect
            std::copy_n(args, 3, r.x);
            protect_data(engine, r, false);
            break;
        case 233: // madvise
            std::copy_n(args, 3, r.x);
            protect_data(engine, r, true);
            break;
        default:
            guest_errno = saved;
            return -38;
    }
    const int64_t rc = (r.x[0] == UINT64_MAX) ? -static_cast<int64_t>(darwin_to_linux_errno(guest_errno ? guest_errno : EINVAL))
                                              : static_cast<int64_t>(r.x[0]);
    guest_errno = saved;
    return rc;
}

void add_bionic_imports(Rewriter& engine, Imports& imports) {
    auto bind = [&](const char* name, Import fn) { imports.emplace(name, engine.add_import(fn)); };
    auto add = [&](const char* name, auto fn) {
        bind(name, [fn](Registers& r, std::string&) {
            artlet_a64_host(&r, reinterpret_cast<void*>(fn), 0, 0);
            return true;
        });
    };
    register_bionic_netdb([&](const char* name, void* fn) {
        // Forward resolver arguments spilled beyond x7.
        int spill = std::strcmp(name, "res_mkquery") == 0 ? 1 :
                    std::strcmp(name, "__res_nmkquery") == 0 ? 2 :
                    std::strcmp(name, "ns_sprintrrf") == 0 ? 4 : 0;
        if (!spill) return add(name, fn);
        bind(name, [fn, spill](Registers& r, std::string&) {
            const auto* stack = reinterpret_cast<const uint64_t*>(r.guest_sp());
            if (spill == 1) artlet_a64_host(&r, fn, stack[0], 0);
            else if (spill == 2) artlet_a64_host(&r, fn, stack[0], stack[1]);
            else artlet_a64_host(&r, fn, stack[0], stack[1], stack[2], stack[3]);
            return true;
        });
    }, true);
    process::install<[](int error) { guest_errno = error; }>(add);
    bionic_system::Api<true, [](int code) { guest_errno = code; }>::install(add);
    files::Api<true, [](int code) { guest_errno = code; }>::install(add);
    charset::install<[](int code) { guest_errno = code; }>(add);
    timers::Api<[](int code) { guest_errno = code; }, [](uintptr_t pc, uintptr_t arg) {
        std::string error;
        Loader::call_native(pc, arg, 0, 0, error);
    }>::install(add);
    constexpr auto set_error = [](int code) { guest_errno = code; };
    constexpr auto invoke = [](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
        std::string error;
        auto result = Loader::call_native4(pc, a, b, c, d, error);
        return error.empty() ? int(result) : -1;
    };
    walk::Api<set_error, invoke>::install(add);
    callbacks::Api<set_error, invoke>::install(
        add, [&](const char* name, void* ptr) { imports.emplace(name, uintptr_t(ptr)); });
    bionic_system::install_pthread_controls<true, [](pthread_t thread) {
        uint64_t tid = 0;
        return thread && !pthread_threadid_np(thread, &tid) && tid <= INT32_MAX ? int(tid) : -1;
    }>(add);
    // LP64 bionic and Darwin share the BSD regex layout and POSIX flags.
    // Reject extensions whose bit values mean something different on Darwin.
    static_assert(sizeof(regex_t) == 32 && offsetof(regex_t, re_nsub) == 8 &&
                  sizeof(regmatch_t) == 16 && sizeof(regoff_t) == 8);
    bind("regcomp", [](Registers& r, std::string&) {
        int flags = int(r.x[2]);
        constexpr int supported = REG_EXTENDED | REG_ICASE | REG_NOSUB | REG_NEWLINE | REG_NOSPEC | REG_PEND;
        r.x[0] = (flags & ~supported) ? REG_INVARG :
            regcomp(reinterpret_cast<regex_t*>(r.x[0]), reinterpret_cast<const char*>(r.x[1]), flags);
        return true;
    });
    bind("regexec", [](Registers& r, std::string&) {
        int flags = int(r.x[4]);
        r.x[0] = (flags & ~(REG_NOTBOL | REG_NOTEOL | REG_STARTEND)) ? REG_INVARG :
            regexec(reinterpret_cast<const regex_t*>(r.x[0]), reinterpret_cast<const char*>(r.x[1]),
                    r.x[2], reinterpret_cast<regmatch_t*>(r.x[3]), flags);
        return true;
    });
    bind("regerror", [](Registers& r, std::string&) {
        r.x[0] = regerror(int(r.x[0]), reinterpret_cast<const regex_t*>(r.x[1]),
                          reinterpret_cast<char*>(r.x[2]), r.x[3]);
        return true;
    });
    bind("regfree", [](Registers& r, std::string&) {
        regfree(reinterpret_cast<regex_t*>(r.x[0]));
        return true;
    });
    bind("pthread_mutex_lock", mutex_op<bionic_pthread_mutex_lock>);
    bind("pthread_mutex_trylock", mutex_op<bionic_pthread_mutex_trylock>);
    bind("pthread_mutex_unlock", mutex_op<bionic_pthread_mutex_unlock>);
    bind("pthread_mutex_destroy", mutex_op<bionic_pthread_mutex_destroy>);
    bind("pthread_mutex_init", [](Registers& r, std::string&) {
        r.x[0] = bionic_pthread_mutex_init(reinterpret_cast<void*>(r.x[0]),
                                           reinterpret_cast<const long*>(r.x[1]));
        return true;
    });
    bind("gettid", [&engine](Registers& r, std::string&) {
        r.x[0] = engine.linux_syscall(178); return true;
    });
    bind("syscall", [&engine](Registers& r, std::string&) {
        auto result = engine.linux_syscall(r.x[0],r.x+1);
        if (result < 0) {
            if (std::getenv("ARTLET_TRACE_SYSCALLS"))
                std::fprintf(stderr, "[syscall] Linux number %llu: %lld\n", r.x[0], result);
            guest_errno = int(-result);
            result = -1;
        }
        r.x[0] = result;
        return true;
    });
    // Keep the target thread in the clock ID. Databases can sample a worker
    // from a different thread, where CLOCK_THREAD_CPUTIME_ID would be wrong.
    bind("pthread_getcpuclockid", [](Registers& r, std::string&) {
        auto thread = reinterpret_cast<pthread_t>(r.x[0]);
        auto* out = reinterpret_cast<int32_t*>(r.x[1]);
        auto port = thread ? pthread_mach_thread_np(thread) : MACH_PORT_NULL;
        if (!out) r.x[0] = EINVAL;
        else if (!MACH_PORT_VALID(port) || port > 0x0fffffff) r.x[0] = ESRCH;
        else {
            *out = int32_t((~uint32_t(port) << 3) | 6u); // Linux per-thread CPUCLOCK_SCHED
            r.x[0] = 0;
        }
        return true;
    });
    bind("clock_gettime", [](Registers& r, std::string&) {
        const auto raw = uint32_t(r.x[0]);
        if (int32_t(raw) < 0 && (raw & 7) == 6) {
            thread_basic_info_data_t info{};
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            auto* out = reinterpret_cast<timespec*>(r.x[1]);
            if (!out || thread_info((~raw) >> 3, THREAD_BASIC_INFO,
                                    reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) {
                guest_errno = out ? EINVAL : EFAULT;
                r.x[0] = -1;
                return true;
            }
            int us = info.user_time.microseconds + info.system_time.microseconds;
            *out = {time_t(info.user_time.seconds) + info.system_time.seconds + us / 1000000,
                    (us % 1000000) * 1000L};
            r.x[0] = 0;
            return true;
        }
        clockid_t id = CLOCK_REALTIME;
        switch (int(r.x[0])) {
            case 0: case 5: break;
            case 1: case 4: case 6: case 7: id = CLOCK_MONOTONIC; break;
            case 2: id = CLOCK_PROCESS_CPUTIME_ID; break;
            case 3: id = CLOCK_THREAD_CPUTIME_ID; break;
            default: guest_errno = EINVAL; r.x[0] = UINT64_MAX; return true;
        }
        r.x[0] = clock_gettime(id, reinterpret_cast<timespec*>(r.x[1]));
        return true;
    });
    bind("atoi", [](Registers& r, std::string&) {
        r.x[0] = std::atoi(reinterpret_cast<const char*>(r.x[0])); return true;
    });
    bind("snprintf", [](Registers& r, std::string&) {
        auto args = variadic(r, 3);
        r.x[0] = translate::format_aapcs64_printf(reinterpret_cast<char*>(r.x[0]), r.x[1],
                                                 reinterpret_cast<const char*>(r.x[2]), args);
        return true;
    });
    bind("__snprintf_chk", [](Registers& r, std::string&) {
        auto args = variadic(r, 5);
        r.x[0] = translate::format_aapcs64_printf(reinterpret_cast<char*>(r.x[0]), r.x[1],
                                                 reinterpret_cast<const char*>(r.x[4]), args);
        return true;
    });
    bind("__android_log_print", [](Registers& r, std::string&) {
        auto args = variadic(r, 3);
        auto message = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[2]), args);
        auto* tag = reinterpret_cast<const char*>(r.x[1]);
        std::fprintf(stderr, "[Android][%s] %s\n", tag ? tag : "", message.c_str());
        r.x[0] = 1;
        return true;
    });
    bind("__android_log_assert", [](Registers& r, std::string& error) {
        const auto* cond = reinterpret_cast<const char*>(r.x[0]);
        const auto* tag = reinterpret_cast<const char*>(r.x[1]);
        const auto* fmt = reinterpret_cast<const char*>(r.x[2]);
        std::string msg;
        if (fmt) {
            auto args = variadic(r, 3);
            msg = translate::format_aapcs64_string(fmt, args);
        }
        std::fprintf(stderr, "[Android][ASSERT][%s] (%s) %s\n",
                     tag ? tag : "", cond ? cond : "", msg.c_str());
        error = "guest __android_log_assert failed";
        return false;
    });
    bind("__android_log_is_loggable", [](Registers& r, std::string&) {
        r.x[0] = (static_cast<int>(r.x[0]) >= static_cast<int>(r.x[2])) ? 1 : 0;
        return true;
    });
    for (auto name : {"vsnprintf", "__vsnprintf_chk"}) {
        bind(name, [checked = name[0] == '_'](Registers& r, std::string&) {
            int i = checked ? 4 : 2;
            translate::Aapcs64ArgCursor args(reinterpret_cast<translate::Aapcs64VaList*>(r.x[i+1]));
            r.x[0] = translate::format_aapcs64_printf(reinterpret_cast<char*>(r.x[0]), r.x[1],
                                                      reinterpret_cast<const char*>(r.x[i]), args);
            return true;
        });
    }
    bind("__android_log_vprint", [](Registers& r, std::string&) {
        translate::Aapcs64ArgCursor args(reinterpret_cast<translate::Aapcs64VaList*>(r.x[3]));
        auto text = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[2]), args);
        std::fprintf(stderr, "[Android][%s] %s\n", reinterpret_cast<const char*>(r.x[1]), text.c_str());
        r.x[0] = 1; return true;
    });
    bind("__errno", [](Registers& r, std::string&) {
        r.x[0] = reinterpret_cast<uintptr_t>(&guest_errno); return true;
    });
    bind("ftruncate", [](Registers& r, std::string&) {
        const int fd = int(r.x[0]);
        if (!regular_file(fd)) { guest_errno = EBADF; r.x[0] = UINT64_MAX; return true; }
        const int rc = resource_limits::truncate_fd(fd, off_t(r.x[1]));
        if (rc == -1) guest_errno = errno;
        r.x[0] = rc;
        return true;
    });
    bind("strncmp", [](Registers& r, std::string&) {
        r.x[0] = std::strncmp(reinterpret_cast<const char*>(r.x[0]),
                              reinterpret_cast<const char*>(r.x[1]), r.x[2]);
        return true;
    });
    bind("getauxval", [](Registers& r, std::string&) {
        switch (r.x[0]) {
            case 6: r.x[0] = getpagesize(); break; // AT_PAGESZ
            case 16: { // AT_HWCAP: FP, ASIMD and (if present) LSE atomics
                int lse = 0;
                size_t size = sizeof(lse);
                sysctlbyname("hw.optional.arm.FEAT_LSE", &lse, &size, nullptr, 0);
                r.x[0] = 3 | (lse ? 1 << 8 : 0);
                break;
            }
            case 26: r.x[0] = 0; break; // AT_HWCAP2
            default: r.x[0] = 0; guest_errno = ENOENT;
        }
        return true;
    });
    bind("__stack_chk_fail", [](Registers&, std::string& error) {
        error = "guest stack protector check failed"; return false;
    });
    bind("getpagesize", [](Registers& r, std::string&) { r.x[0] = getpagesize(); return true; });
    bind("mmap", [&engine](Registers& r, std::string& err) { return map_data(engine, r, err); });
    imports["mmap64"] = imports.at("mmap");
    bind("munmap", [&engine](Registers& r, std::string& err) { return unmap_data(engine, r, err); });
    bind("mremap", [](Registers& r, std::string&) {
        guest_errno = ENOMEM;
        r.x[0] = UINT64_MAX;
        return true;
    });
    bind("gettimeofday", [](Registers& r, std::string&) {
        timeval tv{};
        struct timezone tz{};
        const int rc = gettimeofday(r.x[0] ? &tv : nullptr, r.x[1] ? &tz : nullptr);
        if (rc < 0) {
            guest_errno = darwin_to_linux_errno(errno);
            r.x[0] = UINT64_MAX;
            return true;
        }
        if (r.x[0]) {
            auto* out = reinterpret_cast<int64_t*>(r.x[0]);
            out[0] = static_cast<int64_t>(tv.tv_sec);
            out[1] = static_cast<int64_t>(tv.tv_usec);
        }
        if (r.x[1]) std::memcpy(reinterpret_cast<void*>(r.x[1]), &tz, sizeof(tz));
        r.x[0] = 0;
        return true;
    });
    bind("clock_nanosleep", [](Registers& r, std::string&) {
        const int clk = static_cast<int>(r.x[0]);
        const int flags = static_cast<int>(r.x[1]);
        const auto* req = reinterpret_cast<const timespec*>(r.x[2]);
        auto* rem = reinterpret_cast<timespec*>(r.x[3]);
        if (!req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
            r.x[0] = EINVAL;
            return true;
        }
        timespec rel = *req;
        if (flags & 1) { // TIMER_ABSTIME
            clockid_t id = (clk == 0 || clk == 5) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
            timespec now{};
            clock_gettime(id, &now);
            rel.tv_sec -= now.tv_sec;
            rel.tv_nsec -= now.tv_nsec;
            if (rel.tv_nsec < 0) { --rel.tv_sec; rel.tv_nsec += 1000000000L; }
            if (rel.tv_sec < 0) { r.x[0] = 0; return true; }
        }
        const int rc = nanosleep(&rel, (flags & 1) ? nullptr : rem);
        r.x[0] = rc == 0 ? 0 : darwin_to_linux_errno(errno);
        return true;
    });
    bind("strlcat", [](Registers& r, std::string&) {
        r.x[0] = strlcat(reinterpret_cast<char*>(r.x[0]),
                         reinterpret_cast<const char*>(r.x[1]), r.x[2]);
        return true;
    });
    bind("mincore", [](Registers& r, std::string&) {
        const int rc = mincore(reinterpret_cast<const void*>(r.x[0]), r.x[1],
                               reinterpret_cast<char*>(r.x[2]));
        if (rc < 0) guest_errno = errno;
        r.x[0] = static_cast<int64_t>(rc);
        return true;
    });
    bind("msync", [](Registers& r, std::string&) {
        const auto flags = r.x[2];
        int mode = (flags & 1 ? MS_ASYNC : 0) | (flags & 2 ? MS_INVALIDATE : 0) |
                   (flags & 4 ? MS_SYNC : 0);
        r.x[0] = msync(reinterpret_cast<void*>(r.x[0]), r.x[1], mode);
        if (r.x[0]) guest_errno = errno;
        return true;
    });
    bind("mprotect", [&engine](Registers& r, std::string&) { return protect_data(engine,r,false); });
    bind("madvise", [&engine](Registers& r, std::string&) { return protect_data(engine,r,true); });
}
}  // namespace artlet::guest::a64
