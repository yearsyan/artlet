#include "guest/abi/bionic_sem.hpp"

#include "guest/abi/bionic_diagnostics.hpp"
#include "platform/app_paths.hpp"

#ifdef __APPLE__
#include "guest/abi/arm64_signal.hpp"
#include <chrono>
#include <condition_variable>
#else
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <string>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>

namespace artlet::guest {
namespace {

constexpr uint32_t kBionicSemValueMax = 0x3FFFFFFFu;
constexpr uint32_t kHasWaitersBit = 0x80000000u;
constexpr uint32_t kValueMask = 0x7FFFFFFFu;

// Exact 16-byte Bionic LP64 sem_t layout (`unsigned int count; int __reserved[3];`).
// Packing the HAS_WAITERS flag into bit 31 of `state` ensures sem_post() reads the
// wake decision atomically with the token publish and NEVER dereferences `sem` memory
// afterward (avoiding the classic sem_post vs sem_destroy/free use-after-free race).
struct alignas(4) BionicSemT {
    std::atomic<uint32_t> state;  // bit 31 = HAS_WAITERS, bits 0..30 = count
    uint32_t pshared;
    uint32_t reserved[2];
};

static_assert(sizeof(BionicSemT) == 16, "Bionic LP64 sem_t must be exactly 16 bytes");
static_assert(alignof(BionicSemT) == 4, "Bionic LP64 sem_t alignment must be 4 bytes");

#ifdef __APPLE__
// Darwin's process-local wakeup is only a hint. Recheck the shared word
// periodically for posts from other processes and dispatch guest signals.
struct WaitQueue {
    std::mutex mutex;
    std::condition_variable changed;
};
WaitQueue& queue_for(const void* address) {
    static WaitQueue queues[64];
    return queues[(uintptr_t(address) >> 4) % 64];
}

int futex_wait_clock_abs(std::atomic<uint32_t>* addr, uint32_t expected,
                         clockid_t clock_id, const timespec* deadline, bool) {
    using namespace std::chrono;
    auto& queue = queue_for(addr);
    nanoseconds slice = milliseconds(20);
    if (deadline) {
        timespec now{};
        ::clock_gettime(clock_id, &now);
        if (deadline->tv_sec < now.tv_sec ||
            (deadline->tv_sec == now.tv_sec && deadline->tv_nsec <= now.tv_nsec)) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (deadline->tv_sec <= now.tv_sec + 1) {
            auto remaining = seconds(deadline->tv_sec - now.tv_sec) +
                             nanoseconds(deadline->tv_nsec - now.tv_nsec);
            slice = std::min(slice, remaining);
        }
    }
    {
        Arm64Signals::ConditionWait site(queue.mutex, queue.changed.native_handle());
        std::unique_lock lock(queue.mutex);
        if (addr->load(std::memory_order_acquire) == expected && !site.interrupted())
            queue.changed.wait_for(lock, slice);
    }
    if (Arm64Signals::current().interrupt_futex(deadline != nullptr)) {
        errno = EINTR;
        return -1;
    }
    return 0;
}

int futex_wait_word(std::atomic<uint32_t>* addr, uint32_t expected, bool shared) {
    return futex_wait_clock_abs(addr, expected, CLOCK_REALTIME, nullptr, shared);
}

void futex_wake_all_word(std::atomic<uint32_t>* addr, bool) {
    auto& queue = queue_for(addr);
    std::lock_guard lock(queue.mutex);
    queue.changed.notify_all();
}
#else
int futex_wait_word(std::atomic<uint32_t>* addr, uint32_t expected, bool is_shared) {
    const int op = is_shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE;
    return static_cast<int>(::syscall(
        SYS_futex, reinterpret_cast<uint32_t*>(addr), op, expected, nullptr, nullptr, 0));
}

int futex_wait_clock_abs(std::atomic<uint32_t>* addr,
                         uint32_t expected,
                         clockid_t clock_id,
                         const struct timespec* abs_timeout,
                         bool is_shared) {
    int op = is_shared ? FUTEX_WAIT_BITSET : FUTEX_WAIT_BITSET_PRIVATE;
    if (clock_id == CLOCK_REALTIME) op |= FUTEX_CLOCK_REALTIME;
    return static_cast<int>(::syscall(
        SYS_futex, reinterpret_cast<uint32_t*>(addr), op,
        expected, abs_timeout, nullptr, FUTEX_BITSET_MATCH_ANY));
}

void futex_wake_all_word(std::atomic<uint32_t>* addr, bool is_shared) {
    const int op = is_shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE;
    (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), op, INT_MAX, nullptr, nullptr, 0);
}

#endif

extern "C" int bionic_sem_init(void* raw_sem, int pshared, unsigned int value) {
    if (!raw_sem || value > kBionicSemValueMax) {
        errno = EINVAL;
        return -1;
    }
    auto* sem = static_cast<BionicSemT*>(raw_sem);
    sem->state.store(value & kValueMask, std::memory_order_relaxed);
    sem->pshared = pshared ? 1u : 0u;
    sem->reserved[0] = 0u;
    sem->reserved[1] = 0u;
    std::atomic_thread_fence(std::memory_order_release);
    return 0;
}

extern "C" int bionic_sem_destroy(void* raw_sem) {
    if (!raw_sem) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

extern "C" int bionic_sem_trywait(void* raw_sem) {
    if (!raw_sem) {
        errno = EINVAL;
        return -1;
    }
    auto* sem = static_cast<BionicSemT*>(raw_sem);
    uint32_t cur = sem->state.load(std::memory_order_acquire);
    while ((cur & kValueMask) > 0u) {
        const uint32_t next = (cur & kHasWaitersBit) | ((cur & kValueMask) - 1u);
        if (sem->state.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return 0;
        }
    }
    errno = EAGAIN;
    return -1;
}

extern "C" int bionic_sem_wait(void* raw_sem) {
    if (!raw_sem) {
        errno = EINVAL;
        return -1;
    }
    auto* sem = static_cast<BionicSemT*>(raw_sem);
    const bool is_shared = (sem->pshared != 0u);

    for (;;) {
        uint32_t cur = sem->state.load(std::memory_order_acquire);
        while ((cur & kValueMask) > 0u) {
            const uint32_t next = (cur & kHasWaitersBit) | ((cur & kValueMask) - 1u);
            if (sem->state.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return 0;
            }
        }
        // Count is 0; ensure HAS_WAITERS bit is published before sleeping.
        if (cur == 0u) {
            if (!sem->state.compare_exchange_strong(
                    cur, kHasWaitersBit, std::memory_order_acq_rel, std::memory_order_acquire)) {
                continue;
            }
        }
        if (futex_wait_word(&sem->state, kHasWaitersBit, is_shared) != 0 && errno == EINTR) {
            errno = EINTR;
            return -1;
        }
    }
}

extern "C" int bionic_sem_clockwait(void* raw_sem, clockid_t clock_id, const struct timespec* abs_timeout) {
    if (!raw_sem) {
        errno = EINVAL;
        return -1;
    }
    if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC) {
        errno = EINVAL;
        return -1;
    }
    auto* sem = static_cast<BionicSemT*>(raw_sem);
    const bool is_shared = (sem->pshared != 0u);

    // Fast path: POSIX allows succeeding without checking abs_timeout if already > 0.
    uint32_t cur = sem->state.load(std::memory_order_acquire);
    while ((cur & kValueMask) > 0u) {
        const uint32_t next = (cur & kHasWaitersBit) | ((cur & kValueMask) - 1u);
        if (sem->state.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return 0;
        }
    }
    if (!abs_timeout || abs_timeout->tv_nsec < 0 || abs_timeout->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }

    for (;;) {
        cur = sem->state.load(std::memory_order_acquire);
        while ((cur & kValueMask) > 0u) {
            const uint32_t next = (cur & kHasWaitersBit) | ((cur & kValueMask) - 1u);
            if (sem->state.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return 0;
            }
        }
        if (cur == 0u) {
            if (!sem->state.compare_exchange_strong(
                    cur, kHasWaitersBit, std::memory_order_acq_rel, std::memory_order_acquire)) {
                continue;
            }
        }
        if (futex_wait_clock_abs(&sem->state, kHasWaitersBit, clock_id, abs_timeout, is_shared) != 0) {
            const int saved = errno;
            if (saved == EINTR || saved == ETIMEDOUT || saved == EINVAL) {
                errno = saved;
                return -1;
            }
        }
    }
}

extern "C" int bionic_sem_timedwait(void* raw_sem, const struct timespec* abs_timeout) {
    return bionic_sem_clockwait(raw_sem, CLOCK_REALTIME, abs_timeout);
}

extern "C" int bionic_sem_timedwait_monotonic_np(void* raw_sem, const struct timespec* abs_timeout) {
    return bionic_sem_clockwait(raw_sem, CLOCK_MONOTONIC, abs_timeout);
}

extern "C" int bionic_sem_post(void* raw_sem) {
    if (!raw_sem) {
        errno = EINVAL;
        return -1;
    }
    auto* sem = static_cast<BionicSemT*>(raw_sem);
    // Read pshared BEFORE publishing the token so `sem` is never dereferenced after CAS!
    const bool is_shared = (sem->pshared != 0u);
    uint32_t cur = sem->state.load(std::memory_order_acquire);
    bool had_waiters = false;
    for (;;) {
        const uint32_t val = cur & kValueMask;
        if (val >= kBionicSemValueMax) {
            errno = EOVERFLOW;
            return -1;
        }
        had_waiters = (cur & kHasWaitersBit) != 0u;
        // Clear HAS_WAITERS atomically with increment; if multiple waiters wake, any
        // non-winning waiter will observe 0 and re-set HAS_WAITERS before sleeping.
        const uint32_t next = val + 1u;
        if (sem->state.compare_exchange_weak(
                cur, next, std::memory_order_release, std::memory_order_acquire)) {
            break;
        }
    }
    if (had_waiters) {
        futex_wake_all_word(&sem->state, is_shared);
    }
    return 0;
}

extern "C" int bionic_sem_getvalue(void* raw_sem, int* sval) {
    if (!raw_sem || !sval) {
        errno = EINVAL;
        return -1;
    }
    auto* sem = static_cast<BionicSemT*>(raw_sem);
    *sval = static_cast<int>(sem->state.load(std::memory_order_acquire) & kValueMask);
    return 0;
}

int clock_guest(void* sem, int id, const timespec* deadline) {
    if (id != 0 && id != 1) {
        errno = EINVAL;
        return -1;
    }
    return bionic_sem_clockwait(sem, id ? CLOCK_MONOTONIC : CLOCK_REALTIME, deadline);
}

// Name lookup is relative to the container's VFS. The directory lock
// serializes publication with open/unlink across runtime processes. Once
// opened, the mapping, not the name, owns the lifetime of the semaphore.
struct Descriptor {
    int fd = -1;
    ~Descriptor() {
        int saved = errno;
        if (fd >= 0) ::close(fd);
        errno = saved;
    }
};

struct Named {
    dev_t device;
    ino_t inode;
    unsigned references;
};
std::mutex named_mutex;
std::unordered_map<void*, Named> named;

bool locked_directory(const char* name, Descriptor& dir, std::string& key) {
    if (name && *name == '/') ++name;
    if (!name || !*name || std::strchr(name, '/') || !std::strcmp(name, ".") ||
        !std::strcmp(name, "..")) {
        errno = EINVAL;
        return false;
    }
    if (std::strlen(name) > NAME_MAX - 4) {
        errno = ENAMETOOLONG;
        return false;
    }
    key = std::string("sem.") + name;
    if (!vfs::paths::installed()) {
        errno = ENOENT;
        return false;
    }
    constexpr auto root = "/data/local/tmp/.artlet-semaphores";
    if (vfs::paths::mkdir(root, 0700) && errno != EEXIST) return false;
    dir.fd = vfs::paths::open_host(AT_FDCWD, root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0);
    return dir.fd >= 0 && ::flock(dir.fd, LOCK_EX) == 0;
}

void* open_named(const char* name, int flags, unsigned mode, unsigned value) {
    constexpr int create = 0x40, exclusive = 0x80; // Android O_CREAT and O_EXCL
    Descriptor dir, file;
    std::string key;
    std::lock_guard lock(named_mutex);
    if (!locked_directory(name, dir, key)) return nullptr;
    constexpr int access = O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    bool fresh = false;
    if (flags & create) {
        file.fd = ::openat(dir.fd, key.c_str(), access | O_CREAT | O_EXCL, mode & 0600);
        if (file.fd < 0 && (errno != EEXIST || (flags & exclusive))) return nullptr;
        fresh = file.fd >= 0;
    }
    if (!fresh) file.fd = ::openat(dir.fd, key.c_str(), access);
    if (file.fd < 0) return nullptr;
    auto fail = [&](int error) -> void* {
        if (fresh) ::unlinkat(dir.fd, key.c_str(), 0);
        errno = error;
        return nullptr;
    };
    struct stat st{};
    if (::fstat(file.fd, &st)) return fail(errno);
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) return fail(EINVAL);
    if (fresh) {
        if (value > kBionicSemValueMax) return fail(EINVAL);
        if (::ftruncate(file.fd, sizeof(BionicSemT))) return fail(errno);
    } else {
        if (st.st_size != sizeof(BionicSemT)) return fail(EINVAL);
        for (auto& [p, item] : named) {
            if (st.st_dev != item.device || st.st_ino != item.inode) continue;
            ++item.references;
            return p;
        }
    }
    void* p = ::mmap(nullptr, sizeof(BionicSemT), PROT_READ | PROT_WRITE, MAP_SHARED, file.fd, 0);
    if (p == MAP_FAILED) return fail(errno);
    if (fresh) {
        new (p) BionicSemT{};
        bionic_sem_init(p, 1, value);
    }
    named.emplace(p, Named{st.st_dev, st.st_ino, 1});
    return p;
}

int close_named(void* sem) {
    std::lock_guard lock(named_mutex);
    auto it = named.find(sem);
    if (it == named.end()) {
        errno = EINVAL;
        return -1;
    }
    if (--it->second.references) return 0;
    named.erase(it);
    return ::munmap(sem, sizeof(BionicSemT));
}

int unlink_named(const char* name) {
    Descriptor dir;
    std::string key;
    std::lock_guard lock(named_mutex);
    if (!locked_directory(name, dir, key)) return -1;
    return ::unlinkat(dir.fd, key.c_str(), 0);
}

template <auto Fn> struct Entry;
template <typename Result, class... Args, Result (*Fn)(Args...)>
struct Entry<Fn> {
    static Result run(Args... args) {
        auto result = Fn(args...);
#ifdef __APPLE__
        if constexpr (std::is_pointer_v<Result>) {
            if (!result) diagnostics::set_host_error(errno);
        } else if (result < 0) {
            diagnostics::set_host_error(errno);
        }
#endif
        return result;
    }
};
}  // namespace

void register_bionic_sem_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto ptr) {
        add(name, reinterpret_cast<void*>(ptr));
    };
    reg("sem_init", &Entry<bionic_sem_init>::run);
    reg("sem_destroy", &Entry<bionic_sem_destroy>::run);
    reg("sem_wait", &Entry<bionic_sem_wait>::run);
    reg("sem_trywait", &Entry<bionic_sem_trywait>::run);
    reg("sem_timedwait", &Entry<bionic_sem_timedwait>::run);
    reg("sem_clockwait", &Entry<clock_guest>::run);
    reg("sem_timedwait_monotonic_np", &Entry<bionic_sem_timedwait_monotonic_np>::run);
    reg("sem_post", &Entry<bionic_sem_post>::run);
    reg("sem_getvalue", &Entry<bionic_sem_getvalue>::run);
    reg("sem_open", &Entry<open_named>::run);
    reg("sem_close", &Entry<close_named>::run);
    reg("sem_unlink", &Entry<unlink_named>::run);
}

}  // namespace artlet::guest
