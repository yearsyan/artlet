#pragma once

#include "guest/abi/bionic_mutex.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <thread>
#include <time.h>
#include <unordered_map>

namespace artlet::guest {

namespace c11_threads_detail {

// Bionic <threads.h> return codes
constexpr int kThrdSuccess = 0;
constexpr int kThrdBusy = 1;
constexpr int kThrdError = 2;
constexpr int kThrdNomem = 3;
constexpr int kThrdTimedout = 4;

constexpr int kMtxRecursive = 0x2;
constexpr int kBionicEtimedout = 110;
constexpr int kBionicBarrierSerialThread = -1;

struct HostBarrier {
    std::mutex mu;
    std::condition_variable cv;
    unsigned threshold = 0;
    unsigned count = 0;
    unsigned generation = 0;
};

struct HostC11Mutex {
    std::mutex mu;
    std::condition_variable cv;
    bool recursive = false;
    bool locked = false;
    std::thread::id owner{};
    unsigned depth = 0;

    int lock_impl(const struct timespec* abs_realtime) {
        std::unique_lock<std::mutex> g(mu);
        const auto self = std::this_thread::get_id();
        if (locked && recursive && owner == self) {
            ++depth;
            return kThrdSuccess;
        }
        if (!abs_realtime) {
            cv.wait(g, [&] { return !locked; });
        } else {
            using namespace std::chrono;
            auto deadline = system_clock::time_point(
                duration_cast<system_clock::duration>(
                    seconds(abs_realtime->tv_sec) + nanoseconds(abs_realtime->tv_nsec)));
            if (!cv.wait_until(g, deadline, [&] { return !locked; })) {
                return kThrdTimedout;
            }
        }
        locked = true;
        owner = self;
        depth = 1;
        return kThrdSuccess;
    }

    int trylock_impl() {
        std::lock_guard<std::mutex> g(mu);
        const auto self = std::this_thread::get_id();
        if (!locked) {
            locked = true;
            owner = self;
            depth = 1;
            return kThrdSuccess;
        }
        if (recursive && owner == self) {
            ++depth;
            return kThrdSuccess;
        }
        return kThrdBusy;
    }

    int unlock_impl() {
        std::lock_guard<std::mutex> g(mu);
        if (!locked) return kThrdError;
        if (depth > 1) {
            --depth;
            return kThrdSuccess;
        }
        locked = false;
        depth = 0;
        owner = std::thread::id{};
        cv.notify_one();
        return kThrdSuccess;
    }

    unsigned release_all_for_wait() {
        std::lock_guard<std::mutex> g(mu);
        unsigned saved = depth;
        locked = false;
        depth = 0;
        owner = std::thread::id{};
        cv.notify_one();
        return saved;
    }

    void reacquire_after_wait(unsigned saved_depth) {
        std::unique_lock<std::mutex> g(mu);
        cv.wait(g, [&] { return !locked; });
        locked = true;
        owner = std::this_thread::get_id();
        depth = saved_depth ? saved_depth : 1;
    }
};

struct HostC11Cond {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t signal_seq = 0;
};

template<class T>
struct ThreadObjTable {
    std::mutex mu;
    std::unordered_map<uintptr_t, std::shared_ptr<T>> map;

    std::shared_ptr<T> get_or_create(uintptr_t key) {
        std::lock_guard<std::mutex> lock(mu);
        auto& p = map[key];
        if (!p) p = std::make_shared<T>();
        return p;
    }
    std::shared_ptr<T> find(uintptr_t key) {
        std::lock_guard<std::mutex> lock(mu);
        auto it = map.find(key);
        return it != map.end() ? it->second : nullptr;
    }
    void erase(uintptr_t key) {
        std::lock_guard<std::mutex> lock(mu);
        map.erase(key);
    }
};

inline ThreadObjTable<HostBarrier>& barriers() {
    static auto* t = new ThreadObjTable<HostBarrier>();
    return *t;
}
inline ThreadObjTable<HostC11Mutex>& c11_mutexes() {
    static auto* t = new ThreadObjTable<HostC11Mutex>();
    return *t;
}
inline ThreadObjTable<HostC11Cond>& c11_conds() {
    static auto* t = new ThreadObjTable<HostC11Cond>();
    return *t;
}

inline int timed_bionic_mutex_lock(void* guest_mutex, int bionic_clock_id, const struct timespec* abs_ts) {
    if (!guest_mutex || !abs_ts || abs_ts->tv_nsec < 0 || abs_ts->tv_nsec >= 1000000000L) {
        return EINVAL;
    }
    const clockid_t clk = (bionic_clock_id == 1 || bionic_clock_id == 4 || bionic_clock_id == 6 || bionic_clock_id == 7)
                              ? CLOCK_MONOTONIC
                              : CLOCK_REALTIME;
    for (;;) {
        const int rc = bionic_pthread_mutex_trylock(guest_mutex);
        if (rc != EBUSY) return rc;
        struct timespec now{};
        ::clock_gettime(clk, &now);
        if (now.tv_sec > abs_ts->tv_sec ||
            (now.tv_sec == abs_ts->tv_sec && now.tv_nsec >= abs_ts->tv_nsec)) {
            return kBionicEtimedout;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
}

}  // namespace c11_threads_detail

// Complete POSIX pthread_spin_* / pthread_barrier_* / pthread_*attr_* / pthread_mutex_timedlock* /
// and C11 <threads.h> mtx_* / cnd_* / thrd_current/equal/yield/sleep family shared across
// Linux ARM64 Dynarmic, macOS ARM64 Rewriter, and Linux x86_64.
template<class Add>
void register_arm64_c11_and_pthread_ext(Add add) {
    using namespace c11_threads_detail;
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };

    // ---- 1. POSIX pthread_spin_* (5/5, lock-free atomic directly in guest spinlock_t) ----
    reg("pthread_spin_init", +[](void* lock, int /*pshared*/) -> int {
        if (!lock) return EINVAL;
        std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(lock)).store(0, std::memory_order_relaxed);
        return 0;
    });
    reg("pthread_spin_destroy", +[](void* lock) -> int {
        if (!lock) return EINVAL;
        std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(lock)).store(0, std::memory_order_relaxed);
        return 0;
    });
    reg("pthread_spin_lock", +[](void* lock) -> int {
        if (!lock) return EINVAL;
        std::atomic_ref<uint32_t> state(*static_cast<uint32_t*>(lock));
        while (state.exchange(1, std::memory_order_acquire) != 0) {
            std::this_thread::yield();
        }
        return 0;
    });
    reg("pthread_spin_trylock", +[](void* lock) -> int {
        if (!lock) return EINVAL;
        std::atomic_ref<uint32_t> state(*static_cast<uint32_t*>(lock));
        return state.exchange(1, std::memory_order_acquire) == 0 ? 0 : EBUSY;
    });
    reg("pthread_spin_unlock", +[](void* lock) -> int {
        if (!lock) return EINVAL;
        std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(lock)).store(0, std::memory_order_release);
        return 0;
    });

    // ---- 2. POSIX pthread_barrier_* & pthread_barrierattr_* (8/8) ----
    reg("pthread_barrierattr_init", +[](int* attr) -> int {
        if (!attr) return EINVAL;
        *attr = 0;
        return 0;
    });
    reg("pthread_barrierattr_destroy", +[](int* attr) -> int { return attr ? 0 : EINVAL; });
    reg("pthread_barrierattr_getpshared", +[](const int* attr, int* out) -> int {
        if (!attr || !out) return EINVAL;
        *out = *attr;
        return 0;
    });
    reg("pthread_barrierattr_setpshared", +[](int* attr, int pshared) -> int {
        if (!attr) return EINVAL;
        *attr = pshared;
        return 0;
    });
    reg("pthread_barrier_init", +[](void* barrier, const void*, unsigned count) -> int {
        if (!barrier || count == 0) return EINVAL;
        auto b = barriers().get_or_create(reinterpret_cast<uintptr_t>(barrier));
        std::lock_guard<std::mutex> g(b->mu);
        b->threshold = count;
        b->count = 0;
        b->generation = 0;
        return 0;
    });
    reg("pthread_barrier_destroy", +[](void* barrier) -> int {
        if (!barrier) return EINVAL;
        barriers().erase(reinterpret_cast<uintptr_t>(barrier));
        return 0;
    });
    reg("pthread_barrier_wait", +[](void* barrier) -> int {
        auto b = barriers().find(reinterpret_cast<uintptr_t>(barrier));
        if (!b || b->threshold == 0) return EINVAL;
        std::unique_lock<std::mutex> g(b->mu);
        const unsigned gen = b->generation;
        if (++b->count >= b->threshold) {
            b->count = 0;
            ++b->generation;
            b->cv.notify_all();
            return kBionicBarrierSerialThread;
        }
        b->cv.wait(g, [&] { return b->generation != gen; });
        return 0;
    });

    // ---- 3. POSIX pthread_rwlockattr_* & misc pthread helpers ----
    reg("pthread_rwlockattr_init", +[](long* attr) -> int {
        if (!attr) return EINVAL;
        *attr = 0;
        return 0;
    });
    reg("pthread_rwlockattr_destroy", +[](long* attr) -> int { return attr ? 0 : EINVAL; });
    reg("pthread_rwlockattr_getpshared", +[](const long* attr, int* out) -> int {
        if (!attr || !out) return EINVAL;
        *out = static_cast<int>(*attr & 1);
        return 0;
    });
    reg("pthread_rwlockattr_setpshared", +[](long* attr, int pshared) -> int {
        if (!attr) return EINVAL;
        *attr = (*attr & ~1L) | (pshared ? 1L : 0L);
        return 0;
    });
    reg("pthread_rwlockattr_getkind_np", +[](const long* attr, int* out) -> int {
        if (!attr || !out) return EINVAL;
        *out = static_cast<int>((*attr >> 4) & 0x0F);
        return 0;
    });
    reg("pthread_rwlockattr_setkind_np", +[](long* attr, int pref) -> int {
        if (!attr) return EINVAL;
        *attr = (*attr & ~(0x0FL << 4)) | ((static_cast<long>(pref) & 0x0FL) << 4);
        return 0;
    });
    reg("pthread_sigqueue", +[](pthread_t, int, uintptr_t) -> int { return 38; });

    // ---- 5. C11 <threads.h> mtx_* / cnd_* / thrd_current / equal / yield / sleep ----
    reg("mtx_init", +[](void* mtx, int type) -> int {
        if (!mtx) return kThrdError;
        auto m = c11_mutexes().get_or_create(reinterpret_cast<uintptr_t>(mtx));
        std::lock_guard<std::mutex> g(m->mu);
        m->recursive = (type & kMtxRecursive) != 0;
        m->locked = false;
        m->depth = 0;
        return kThrdSuccess;
    });
    reg("mtx_destroy", +[](void* mtx) {
        if (mtx) c11_mutexes().erase(reinterpret_cast<uintptr_t>(mtx));
    });
    reg("mtx_lock", +[](void* mtx) -> int {
        if (!mtx) return kThrdError;
        return c11_mutexes().get_or_create(reinterpret_cast<uintptr_t>(mtx))->lock_impl(nullptr);
    });
    reg("mtx_trylock", +[](void* mtx) -> int {
        if (!mtx) return kThrdError;
        return c11_mutexes().get_or_create(reinterpret_cast<uintptr_t>(mtx))->trylock_impl();
    });
    reg("mtx_timedlock", +[](void* mtx, const struct timespec* ts) -> int {
        if (!mtx || !ts) return kThrdError;
        return c11_mutexes().get_or_create(reinterpret_cast<uintptr_t>(mtx))->lock_impl(ts);
    });
    reg("mtx_unlock", +[](void* mtx) -> int {
        if (!mtx) return kThrdError;
        auto m = c11_mutexes().find(reinterpret_cast<uintptr_t>(mtx));
        return m ? m->unlock_impl() : kThrdError;
    });
    reg("cnd_init", +[](void* cnd) -> int {
        if (!cnd) return kThrdError;
        c11_conds().get_or_create(reinterpret_cast<uintptr_t>(cnd));
        return kThrdSuccess;
    });
    reg("cnd_destroy", +[](void* cnd) {
        if (cnd) c11_conds().erase(reinterpret_cast<uintptr_t>(cnd));
    });
    reg("cnd_signal", +[](void* cnd) -> int {
        if (!cnd) return kThrdError;
        auto c = c11_conds().get_or_create(reinterpret_cast<uintptr_t>(cnd));
        {
            std::lock_guard<std::mutex> g(c->mu);
            ++c->signal_seq;
        }
        c->cv.notify_one();
        return kThrdSuccess;
    });
    reg("cnd_broadcast", +[](void* cnd) -> int {
        if (!cnd) return kThrdError;
        auto c = c11_conds().get_or_create(reinterpret_cast<uintptr_t>(cnd));
        {
            std::lock_guard<std::mutex> g(c->mu);
            ++c->signal_seq;
        }
        c->cv.notify_all();
        return kThrdSuccess;
    });
    reg("cnd_wait", +[](void* cnd, void* mtx) -> int {
        if (!cnd || !mtx) return kThrdError;
        auto c = c11_conds().get_or_create(reinterpret_cast<uintptr_t>(cnd));
        auto m = c11_mutexes().get_or_create(reinterpret_cast<uintptr_t>(mtx));
        std::unique_lock<std::mutex> g(c->mu);
        const uint64_t seq = c->signal_seq;
        const unsigned saved = m->release_all_for_wait();
        c->cv.wait(g, [&] { return c->signal_seq != seq; });
        g.unlock();
        m->reacquire_after_wait(saved);
        return kThrdSuccess;
    });
    reg("cnd_timedwait", +[](void* cnd, void* mtx, const struct timespec* ts) -> int {
        if (!cnd || !mtx || !ts) return kThrdError;
        auto c = c11_conds().get_or_create(reinterpret_cast<uintptr_t>(cnd));
        auto m = c11_mutexes().get_or_create(reinterpret_cast<uintptr_t>(mtx));
        using namespace std::chrono;
        auto deadline = system_clock::time_point(
            duration_cast<system_clock::duration>(seconds(ts->tv_sec) + nanoseconds(ts->tv_nsec)));
        std::unique_lock<std::mutex> g(c->mu);
        const uint64_t seq = c->signal_seq;
        const unsigned saved = m->release_all_for_wait();
        const bool ok = c->cv.wait_until(g, deadline, [&] { return c->signal_seq != seq; });
        g.unlock();
        m->reacquire_after_wait(saved);
        return ok ? kThrdSuccess : kThrdTimedout;
    });
    reg("thrd_current", +[]() -> pthread_t { return ::pthread_self(); });
    reg("thrd_equal", +[](pthread_t a, pthread_t b) -> int { return ::pthread_equal(a, b); });
    reg("thrd_yield", +[]() { ::sched_yield(); });
    reg("thrd_sleep", +[](const struct timespec* dur, struct timespec* rem) -> int {
        if (!dur) return -2;
        if (::nanosleep(dur, rem) == 0) return 0;
        return errno == EINTR ? -1 : -2;
    });
}

}  // namespace artlet::guest
