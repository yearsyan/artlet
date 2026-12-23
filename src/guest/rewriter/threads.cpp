#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/abi/guest_tls.hpp"
#include "guest/libdl.hpp"
#include "guest/proc_maps.hpp"
#include "guest/abi/arm64_c11_threads.hpp"
#include "guest/rewriter/platform.hpp"
#include "guest/abi/bionic_mutex.hpp"
#include "guest/abi/bionic_sem.hpp"
#include "platform/pal.hpp"

#include <pthread.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace artlet::guest::a64 {
namespace {

template<class T> struct Registry {
    static constexpr size_t kShards = 64;
    struct alignas(64) Shard {
        std::mutex mu;
        std::unordered_map<uint64_t, std::shared_ptr<T>> entries;
    };
    std::array<Shard, kShards> shards;

    Shard& shard_for(uint64_t key) {
        uint64_t h = key >> 2;
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        return shards[h & (kShards - 1)];
    }

    std::shared_ptr<T> operator()(uint64_t key) {
        Shard& s = shard_for(key);
        std::lock_guard lock(s.mu);
        auto& item = s.entries[key];
        if (!item) item = std::make_shared<T>();
        return item;
    }
    void remove(uint64_t key) {
        Shard& s = shard_for(key);
        std::shared_ptr<T> removed;
        {
            std::lock_guard lock(s.mu);
            auto it = s.entries.find(key);
            if (it != s.entries.end()) {
                removed = std::move(it->second);
                s.entries.erase(it);
            }
        }
    }
};

struct Cond : Arm64Condition {
    Cond() { pthread_cond_init(&cv, nullptr); }
    bool monotonic = false;
    ~Cond() { pthread_cond_destroy(&cv); }
};
struct Rw {
    pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
    ~Rw() { pthread_rwlock_destroy(&rw); }
};
Registry<Cond> conds;
Registry<Rw> locks;
Registry<std::once_flag> once_flags;

struct Start {
    Rewriter* engine;
    uintptr_t pc;
    uintptr_t data;
    dl::Lease lease;
};

void* start(void* ptr) {
    std::unique_ptr<Start> info(static_cast<Start*>(ptr));
    Arguments args;
    args.x[0] = info->data;
    Result result{};
    std::string error;
    callbacks::begin_thread();
    if (!info->engine->invoke(info->pc, args, &result, error)) {
        std::fprintf(stderr, "[thread] entry=0x%llx error=%s\n", uint64_t(info->pc), error.c_str());
        return nullptr;
    }
    callbacks::finish_native_routine();
    return reinterpret_cast<void*>(result.x0);
}

// Guest-owned TLS key namespace backed by a single host pthread_key_t.
// Isolates guest keys from host pthread_key_t reuse, makes getspecific/setspecific
// lock-free with zero per-call heap allocations, and uses odd/even generations
// so deleted or recycled keys never observe stale values or stale destructors.
constexpr unsigned kMaxGuestTlsKeys = 1024;

struct GuestKeyMeta {
    std::atomic<uint64_t> gen{0};   // even = free, odd = active
    std::atomic<uintptr_t> dtor{0};
};

struct GuestTlsTable {
    Rewriter* engine = nullptr;
    std::array<uint64_t, kMaxGuestTlsKeys> gens{};
    std::array<uintptr_t, kMaxGuestTlsKeys> vals{};
};

std::array<GuestKeyMeta, kMaxGuestTlsKeys> g_guest_keys{};
std::mutex g_guest_keys_mu;
std::vector<unsigned> g_free_guest_keys;
unsigned g_next_guest_key = 0;

pthread_once_t g_guest_tls_once = PTHREAD_ONCE_INIT;
pthread_key_t g_guest_tls_host_key{};
thread_local GuestTlsTable* tl_guest_tls_table = nullptr;

void destroy_guest_tls_table(void* arg) {
    auto* table = static_cast<GuestTlsTable*>(arg);
    if (!table) return;
    tl_guest_tls_table = table;
    // Java-created workers can enter guest code without finish_native_routine().
    // C++ thread_local destructors need the emutls storage owned by pthread keys.
    // Darwin may run this key before the registry's own destructor.
    auto& tls = GuestTlsRegistry::instance();
    tls.run_thread_atexit();
    for (int pass = 0; pass < PTHREAD_DESTRUCTOR_ITERATIONS; ++pass) {
        bool ran = false;
        for (unsigned k = 0; k < kMaxGuestTlsKeys; ++k) {
            const uintptr_t val = table->vals[k];
            if (!val) continue;
            const uint64_t g = g_guest_keys[k].gen.load(std::memory_order_acquire);
            if ((g & 1u) == 0 || table->gens[k] != g) {
                table->vals[k] = 0;
                continue;
            }
            const uintptr_t dtor = g_guest_keys[k].dtor.load(std::memory_order_relaxed);
            if (!dtor || !table->engine) continue;
            table->vals[k] = 0;
            ran = true;
            Arguments args;
            args.x[0] = val;
            std::string error;
            if (!table->engine->invoke(dtor, args, nullptr, error)) {
                std::fprintf(stderr, "[thread] TLS destructor: %s\n", error.c_str());
            }
        }
        if (!ran) break;
        // Key destructors can initialize new C++ thread_locals.
        tls.run_thread_atexit();
    }
    tl_guest_tls_table = nullptr;
    delete table;
}

void init_guest_tls_host_key() {
    pthread_key_create(&g_guest_tls_host_key, destroy_guest_tls_table);
}

GuestTlsTable* get_guest_tls_table(bool create) {
    if (tl_guest_tls_table) return tl_guest_tls_table;
    pthread_once(&g_guest_tls_once, init_guest_tls_host_key);
    auto* table = static_cast<GuestTlsTable*>(pthread_getspecific(g_guest_tls_host_key));
    if (!table && create) {
        table = new GuestTlsTable();
        if (pthread_setspecific(g_guest_tls_host_key, table) != 0) {
            delete table;
            return nullptr;
        }
    }
    tl_guest_tls_table = table;
    return table;
}

int create_guest_tls_key(uintptr_t dtor, unsigned* out_key) {
    if (!out_key) return EINVAL;
    pthread_once(&g_guest_tls_once, init_guest_tls_host_key);
    std::lock_guard lock(g_guest_keys_mu);
    unsigned k = 0;
    if (!g_free_guest_keys.empty()) {
        k = g_free_guest_keys.back();
        g_free_guest_keys.pop_back();
    } else if (g_next_guest_key < kMaxGuestTlsKeys) {
        k = g_next_guest_key++;
    } else {
        return EAGAIN;
    }
    if (dtor) dl::pin_address(dtor);
    g_guest_keys[k].dtor.store(dtor, std::memory_order_relaxed);
    const uint64_t prev = g_guest_keys[k].gen.load(std::memory_order_relaxed);
    g_guest_keys[k].gen.store(prev + 1, std::memory_order_release);  // even -> odd (active)
    *out_key = k;
    return 0;
}

int delete_guest_tls_key(unsigned k) {
    if (k >= kMaxGuestTlsKeys) return EINVAL;
    std::lock_guard lock(g_guest_keys_mu);
    const uint64_t g = g_guest_keys[k].gen.load(std::memory_order_relaxed);
    if ((g & 1u) == 0) return EINVAL;
    g_guest_keys[k].gen.store(g + 1, std::memory_order_release);  // odd -> even (inactive)
    g_guest_keys[k].dtor.store(0, std::memory_order_relaxed);
    g_free_guest_keys.push_back(k);
    return 0;
}

uintptr_t get_guest_tls_value(unsigned k) {
    if (k >= kMaxGuestTlsKeys) return 0;
    const uint64_t g = g_guest_keys[k].gen.load(std::memory_order_acquire);
    if ((g & 1u) == 0) return 0;
    auto* table = get_guest_tls_table(false);
    if (!table || table->gens[k] != g) return 0;
    return table->vals[k];
}

int set_guest_tls_value(Rewriter& engine, unsigned k, uintptr_t val) {
    if (k >= kMaxGuestTlsKeys) return EINVAL;
    const uint64_t g = g_guest_keys[k].gen.load(std::memory_order_acquire);
    if ((g & 1u) == 0) return EINVAL;
    auto* table = get_guest_tls_table(val != 0);
    if (!table) return val ? ENOMEM : 0;
    table->engine = &engine;
    table->gens[k] = g;
    table->vals[k] = val;
    return 0;
}

struct Attr {
    int detach;
    bool has_guard;
    void* base;
    size_t size;
    size_t guard_size;
    int policy;
    int priority;
    int inherit_sched;
    int scope;
};
static_assert(sizeof(Attr) <= 56);

}  // namespace

void install_threads(Rewriter& engine, Imports& imports) {
    auto bind = [&](const char* name, Import fn) { imports[name] = engine.add_import(std::move(fn)); };
    auto host = [&](const char* name, auto fn) {
        bind(name, [fn](Registers& r, std::string&) {
            artlet_a64_host(&r, reinterpret_cast<void*>(fn), 0, 0);
            return true;
        });
    };
    host("pthread_mutexattr_init", &bionic_pthread_mutexattr_init);
    host("pthread_mutexattr_destroy", &bionic_pthread_mutexattr_destroy);
    host("pthread_mutexattr_settype", &bionic_pthread_mutexattr_settype);
    host("pthread_mutexattr_gettype", &bionic_pthread_mutexattr_gettype);
    host("pthread_mutexattr_setpshared", &bionic_pthread_mutexattr_setpshared);
    host("pthread_mutexattr_getpshared", &bionic_pthread_mutexattr_getpshared);
    bind("pthread_mutexattr_getprotocol", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = static_cast<int>((*reinterpret_cast<const long*>(r.x[0]) >> 16) & 0xFFL);
        r.x[0] = 0;
        return true;
    });
    bind("pthread_mutexattr_setprotocol", [](Registers& r, std::string&) {
        if (!r.x[0]) { r.x[0] = EINVAL; return true; }
        auto* a = reinterpret_cast<long*>(r.x[0]);
        *a = (*a & ~(0xFFL << 16)) | ((static_cast<long>(r.x[1]) & 0xFFL) << 16);
        r.x[0] = 0;
        return true;
    });
    bind("pthread_mutex_timedlock", [](Registers& r, std::string&) {
        r.x[0] = c11_threads_detail::timed_bionic_mutex_lock(
            reinterpret_cast<void*>(r.x[0]), 0, reinterpret_cast<const timespec*>(r.x[1]));
        return true;
    });
    bind("pthread_mutex_clocklock", [](Registers& r, std::string&) {
        r.x[0] = c11_threads_detail::timed_bionic_mutex_lock(
            reinterpret_cast<void*>(r.x[0]), static_cast<int>(r.x[1]),
            reinterpret_cast<const timespec*>(r.x[2]));
        return true;
    });
    bind("pthread_mutex_timedlock_monotonic_np", [](Registers& r, std::string&) {
        r.x[0] = c11_threads_detail::timed_bionic_mutex_lock(
            reinterpret_cast<void*>(r.x[0]), 1, reinterpret_cast<const timespec*>(r.x[1]));
        return true;
    });
    bind("pthread_condattr_init", [](Registers& r, std::string&) {
        *reinterpret_cast<int*>(r.x[0]) = 0; r.x[0] = 0; return true;
    });
    bind("pthread_condattr_setclock", [](Registers& r, std::string&) {
        *reinterpret_cast<int*>(r.x[0]) = int(r.x[1]); r.x[0] = 0; return true;
    });
    bind("pthread_condattr_getclock", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = *reinterpret_cast<const int*>(r.x[0]);
        r.x[0] = 0;
        return true;
    });
    bind("pthread_condattr_getpshared", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = 0;
        r.x[0] = 0;
        return true;
    });
    bind("pthread_condattr_setpshared", [](Registers& r, std::string&) {
        r.x[0] = r.x[0] ? 0 : EINVAL;
        return true;
    });
    bind("pthread_condattr_destroy", [](Registers& r, std::string&) { r.x[0] = 0; return true; });
    bind("pthread_cond_init", [](Registers& r, std::string&) {
        conds(r.x[0])->monotonic = r.x[1] && *reinterpret_cast<int*>(r.x[1]) == 1;
        r.x[0] = 0; return true;
    });
    bind("pthread_cond_destroy", [](Registers& r, std::string&) {
        conds.remove(r.x[0]); r.x[0] = 0; return true;
    });
    bind("pthread_cond_broadcast", [](Registers& r, std::string&) {
        r.x[0] = conds(r.x[0])->notify(true); return true;
    });
    bind("pthread_cond_signal", [](Registers& r, std::string&) {
        r.x[0] = conds(r.x[0])->notify(false); return true;
    });
    for (bool timed : {false,true}) {
        bind(timed ? "pthread_cond_timedwait" : "pthread_cond_wait", [timed](Registers& r, std::string&) {
            auto item = conds(r.x[0]);
            auto mutex = get_or_create_host_mutex(reinterpret_cast<void*>(r.x[1]));
            int rc;
            if (!timed) {
                rc = Arm64Signals::wait(item.get(), &mutex->native);
            } else {
                timespec ts = *reinterpret_cast<timespec*>(r.x[2]);
                if (item->monotonic) {
                    timespec now;
                    clock_gettime(CLOCK_MONOTONIC, &now);
                    ts.tv_sec -= now.tv_sec;
                    if ((ts.tv_nsec -= now.tv_nsec) < 0) { --ts.tv_sec; ts.tv_nsec += 1000000000; }
                    if (ts.tv_sec < 0) ts = {};
                    rc = pthread_cond_timedwait_relative_np(&item->cv, &mutex->native, &ts);
                } else rc = pthread_cond_timedwait(&item->cv, &mutex->native, &ts);
            }
            r.x[0] = rc == ETIMEDOUT ? 110 : rc;
            return true;
        });
    }
    auto cond_clockwait_impl = [](uint64_t cond_ptr, uint64_t mtx_ptr, int clk_id, const timespec* in_ts) -> int {
        if (!in_ts || in_ts->tv_nsec < 0 || in_ts->tv_nsec >= 1000000000L) return EINVAL;
        auto item = conds(cond_ptr);
        auto mutex = get_or_create_host_mutex(reinterpret_cast<void*>(mtx_ptr));
        timespec ts = *in_ts;
        int rc;
        if (clk_id == 1 || clk_id == 4 || clk_id == 6 || clk_id == 7) {
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            ts.tv_sec -= now.tv_sec;
            if ((ts.tv_nsec -= now.tv_nsec) < 0) { --ts.tv_sec; ts.tv_nsec += 1000000000L; }
            if (ts.tv_sec < 0) ts = {};
            rc = pthread_cond_timedwait_relative_np(&item->cv, &mutex->native, &ts);
        } else {
            rc = pthread_cond_timedwait(&item->cv, &mutex->native, &ts);
        }
        return rc == ETIMEDOUT ? 110 : rc;
    };
    bind("pthread_cond_clockwait", [cond_clockwait_impl](Registers& r, std::string&) {
        r.x[0] = cond_clockwait_impl(r.x[0], r.x[1], static_cast<int>(r.x[2]),
                                     reinterpret_cast<const timespec*>(r.x[3]));
        return true;
    });
    bind("pthread_cond_timedwait_monotonic_np", [cond_clockwait_impl](Registers& r, std::string&) {
        r.x[0] = cond_clockwait_impl(r.x[0], r.x[1], 1, reinterpret_cast<const timespec*>(r.x[2]));
        return true;
    });
    bind("pthread_rwlock_init", [](Registers& r, std::string&) { locks(r.x[0]); r.x[0] = 0; return true; });
    bind("pthread_rwlock_destroy", [](Registers& r, std::string&) { locks.remove(r.x[0]); r.x[0] = 0; return true; });
    auto rw = [&](const char* name, auto fn) {
        bind(name, [fn](Registers& r, std::string&) { r.x[0] = fn(&locks(r.x[0])->rw); return true; });
    };
    rw("pthread_rwlock_rdlock", pthread_rwlock_rdlock);
    rw("pthread_rwlock_tryrdlock", pthread_rwlock_tryrdlock);
    rw("pthread_rwlock_wrlock", pthread_rwlock_wrlock);
    rw("pthread_rwlock_trywrlock", pthread_rwlock_trywrlock);
    rw("pthread_rwlock_unlock", pthread_rwlock_unlock);
    auto rw_timed = [](uint64_t rw_ptr, bool write, int clk_id, const timespec* abs_ts) -> int {
        if (!abs_ts || abs_ts->tv_nsec < 0 || abs_ts->tv_nsec >= 1000000000L) return EINVAL;
        auto item = locks(rw_ptr);
        const clockid_t clk = (clk_id == 1 || clk_id == 4 || clk_id == 6 || clk_id == 7)
                                  ? CLOCK_MONOTONIC : CLOCK_REALTIME;
        for (;;) {
            const int rc = write ? pthread_rwlock_trywrlock(&item->rw) : pthread_rwlock_tryrdlock(&item->rw);
            if (rc != EBUSY) return rc;
            timespec now{};
            clock_gettime(clk, &now);
            if (now.tv_sec > abs_ts->tv_sec ||
                (now.tv_sec == abs_ts->tv_sec && now.tv_nsec >= abs_ts->tv_nsec)) {
                return 110;  // Linux ETIMEDOUT
            }
            std::this_thread::sleep_for(std::chrono::microseconds(250));
        }
    };
    bind("pthread_rwlock_timedrdlock", [rw_timed](Registers& r, std::string&) {
        r.x[0] = rw_timed(r.x[0], false, 0, reinterpret_cast<const timespec*>(r.x[1])); return true;
    });
    bind("pthread_rwlock_clockrdlock", [rw_timed](Registers& r, std::string&) {
        r.x[0] = rw_timed(r.x[0], false, int(r.x[1]), reinterpret_cast<const timespec*>(r.x[2])); return true;
    });
    bind("pthread_rwlock_timedrdlock_monotonic_np", [rw_timed](Registers& r, std::string&) {
        r.x[0] = rw_timed(r.x[0], false, 1, reinterpret_cast<const timespec*>(r.x[1])); return true;
    });
    bind("pthread_rwlock_timedwrlock", [rw_timed](Registers& r, std::string&) {
        r.x[0] = rw_timed(r.x[0], true, 0, reinterpret_cast<const timespec*>(r.x[1])); return true;
    });
    bind("pthread_rwlock_clockwrlock", [rw_timed](Registers& r, std::string&) {
        r.x[0] = rw_timed(r.x[0], true, int(r.x[1]), reinterpret_cast<const timespec*>(r.x[2])); return true;
    });
    bind("pthread_rwlock_timedwrlock_monotonic_np", [rw_timed](Registers& r, std::string&) {
        r.x[0] = rw_timed(r.x[0], true, 1, reinterpret_cast<const timespec*>(r.x[1])); return true;
    });
    // End the guest invocation via the gateway return sentinel. The owning
    // pthread trampoline handles TLS teardown and forwards x0 to join.
    bind("pthread_exit", [](Registers& r, std::string&) {
        callbacks::finish_native_routine();
        r.x[30] = Rewriter::kReturn;
        return true;
    });
    bind("pthread_once", [&engine](Registers& r, std::string& error) {
        auto* flag = reinterpret_cast<uint32_t*>(r.x[0]);
        if (std::atomic_ref<uint32_t>(*flag).load(std::memory_order_acquire) != 2) {
            auto gate = once_flags(r.x[0]);
            std::call_once(*gate, [&] {
                // Another thread may have finished and removed its registry
                // entry between the first load and acquiring this gate.
                if (std::atomic_ref<uint32_t>(*flag).load(std::memory_order_acquire) == 2) return;
                if (engine.invoke(r.x[1], {}, nullptr, error))
                    std::atomic_ref<uint32_t>(*flag).store(2, std::memory_order_release);
            });
            once_flags.remove(r.x[0]);
        }
        r.x[0] = 0;
        return error.empty();
    });

    bind("pthread_attr_init", [](Registers& r, std::string&) {
        auto& a = *reinterpret_cast<Attr*>(r.x[0]);
        a = {};
        a.has_guard = true;
        a.guard_size = procfs::guest_page_size();
        r.x[0] = 0;
        return true;
    });
    bind("pthread_attr_destroy", [](Registers& r, std::string&) { r.x[0] = 0; return true; });
    bind("pthread_attr_setstacksize", [](Registers& r, std::string&) {
        reinterpret_cast<Attr*>(r.x[0])->size = r.x[1]; r.x[0] = 0; return true;
    });
    bind("pthread_attr_getstacksize", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        const size_t sz = reinterpret_cast<const Attr*>(r.x[0])->size;
        *reinterpret_cast<size_t*>(r.x[1]) = sz ? sz : (8u << 20);
        r.x[0] = 0;
        return true;
    });
    bind("pthread_attr_setdetachstate", [](Registers& r, std::string&) {
        reinterpret_cast<Attr*>(r.x[0])->detach = int(r.x[1]); r.x[0] = 0; return true;
    });
    bind("pthread_attr_getdetachstate", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = reinterpret_cast<const Attr*>(r.x[0])->detach;
        r.x[0] = 0;
        return true;
    });
    bind("pthread_attr_setschedpolicy", [](Registers& r, std::string&) {
        if (!r.x[0]) { r.x[0] = EINVAL; return true; }
        reinterpret_cast<Attr*>(r.x[0])->policy = int(r.x[1]);
        r.x[0] = 0;
        return true;
    });
    bind("pthread_attr_getschedpolicy", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = reinterpret_cast<const Attr*>(r.x[0])->policy;
        r.x[0] = 0;
        return true;
    });
    bind("pthread_attr_setschedparam", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        reinterpret_cast<Attr*>(r.x[0])->priority = *reinterpret_cast<const int*>(r.x[1]);
        r.x[0] = 0;
        return true;
    });
    bind("pthread_attr_getschedparam", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = reinterpret_cast<const Attr*>(r.x[0])->priority;
        r.x[0] = 0;
        return true;
    });
    bind("pthread_getattr_np", [](Registers& r, std::string&) {
        auto thread = reinterpret_cast<pthread_t>(r.x[0]);
        auto& a = *reinterpret_cast<Attr*>(r.x[1]);
        a = {};
        a.size = pthread_get_stacksize_np(thread);
        a.base = static_cast<char*>(pthread_get_stackaddr_np(thread)) - a.size;
        a.has_guard = true;
        a.guard_size = procfs::guest_page_size();
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_getstack", [](Registers& r, std::string&) {
        auto a = *reinterpret_cast<const Attr*>(r.x[0]);
        *reinterpret_cast<void**>(r.x[1]) = a.base;
        *reinterpret_cast<size_t*>(r.x[2]) = a.size;
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_setstack", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1] || !r.x[2]) { r.x[0] = EINVAL; return true; }
        auto& a = *reinterpret_cast<Attr*>(r.x[0]);
        a.base = reinterpret_cast<void*>(r.x[1]);
        a.size = r.x[2];
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_getguardsize", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        const auto& a = *reinterpret_cast<const Attr*>(r.x[0]);
        *reinterpret_cast<size_t*>(r.x[1]) = a.has_guard ? a.guard_size : procfs::guest_page_size();
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_setguardsize", [](Registers& r, std::string&) {
        if (!r.x[0]) { r.x[0] = EINVAL; return true; }
        auto& a = *reinterpret_cast<Attr*>(r.x[0]);
        a.has_guard = true;
        a.guard_size = r.x[1];
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_getinheritsched", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = reinterpret_cast<const Attr*>(r.x[0])->inherit_sched;
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_setinheritsched", [](Registers& r, std::string&) {
        if (!r.x[0]) { r.x[0] = EINVAL; return true; }
        reinterpret_cast<Attr*>(r.x[0])->inherit_sched = int(r.x[1]);
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_getscope", [](Registers& r, std::string&) {
        if (!r.x[0] || !r.x[1]) { r.x[0] = EINVAL; return true; }
        *reinterpret_cast<int*>(r.x[1]) = reinterpret_cast<const Attr*>(r.x[0])->scope;
        r.x[0] = 0; return true;
    });
    bind("pthread_attr_setscope", [](Registers& r, std::string&) {
        if (!r.x[0]) { r.x[0] = EINVAL; return true; }
        reinterpret_cast<Attr*>(r.x[0])->scope = int(r.x[1]);
        r.x[0] = 0; return true;
    });
    bind("pthread_gettid_np", [](Registers& r, std::string&) {
        uint64_t tid = 0;
        const int rc = pthread_threadid_np(reinterpret_cast<pthread_t>(r.x[0]), &tid);
        r.x[0] = rc == 0 ? tid : 0;
        return true;
    });
    bind("pthread_create", [&engine](Registers& r, std::string& error) {
        if (!engine.contains(r.x[2])) { error = "invalid thread entry"; return false; }
        auto* a = reinterpret_cast<const Attr*>(r.x[1]);
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        if (a && a->detach) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        const size_t host_page = pal::page_size();
        size_t size = std::max<size_t>(a ? a->size : 0, 8u << 20);
        if (size > SIZE_MAX - (host_page - 1)) {
            pthread_attr_destroy(&attr);
            r.x[0] = EINVAL;
            return true;
        }
        const size_t aligned_stack = (size + host_page - 1) & ~(host_page - 1);
        int rc = pthread_attr_setstacksize(&attr, aligned_stack);
        if (!rc && a && a->has_guard) {
            size_t host_guard = 0;
            if (a->guard_size > 0) {
                if (a->guard_size > SIZE_MAX - (host_page - 1)) {
                    pthread_attr_destroy(&attr);
                    r.x[0] = EINVAL;
                    return true;
                }
                host_guard = std::min<size_t>((a->guard_size + host_page - 1) & ~(host_page - 1),
                                              aligned_stack / 2);
            }
            rc = pthread_attr_setguardsize(&attr, host_guard);
        }
        if (rc) {
            pthread_attr_destroy(&attr);
            r.x[0] = rc;
            return true;
        }
        auto* info = new Start{&engine, r.x[2], r.x[3], dl::retain(r.x[2])};
        rc = pthread_create(reinterpret_cast<pthread_t*>(r.x[0]), &attr, start, info);
        if (rc) delete info;
        pthread_attr_destroy(&attr);
        r.x[0] = rc;
        return true;
    });
    bind("pthread_key_create", [](Registers& r, std::string&) {
        r.x[0] = create_guest_tls_key(r.x[1], reinterpret_cast<unsigned*>(r.x[0]));
        return true;
    });
    bind("pthread_key_delete", [](Registers& r, std::string&) {
        r.x[0] = delete_guest_tls_key(unsigned(r.x[0]));
        return true;
    });
    bind("pthread_getspecific", [](Registers& r, std::string&) {
        r.x[0] = get_guest_tls_value(unsigned(r.x[0]));
        return true;
    });
    bind("pthread_setspecific", [&engine](Registers& r, std::string&) {
        r.x[0] = set_guest_tls_value(engine, unsigned(r.x[0]), r.x[1]);
        return true;
    });
    register_bionic_sem_symbols(host);

    // ---- C11 <threads.h> thread/once/tss bindings (completing 25/25 C11 threads) ----
    bind("thrd_create", [&engine](Registers& r, std::string& error) {
        if (!r.x[0] || !engine.contains(r.x[1])) {
            r.x[0] = c11_threads_detail::kThrdError;
            return true;
        }
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20);
        auto* info = new Start{&engine, r.x[1], r.x[2], dl::retain(r.x[1])};
        int rc = pthread_create(reinterpret_cast<pthread_t*>(r.x[0]), &attr, start, info);
        if (rc) delete info;
        pthread_attr_destroy(&attr);
        r.x[0] = rc == 0 ? c11_threads_detail::kThrdSuccess
                         : (rc == ENOMEM ? c11_threads_detail::kThrdNomem : c11_threads_detail::kThrdError);
        return true;
    });
    bind("thrd_detach", [](Registers& r, std::string&) {
        const int rc = pthread_detach(reinterpret_cast<pthread_t>(r.x[0]));
        r.x[0] = rc == 0 ? c11_threads_detail::kThrdSuccess : c11_threads_detail::kThrdError;
        return true;
    });
    bind("thrd_join", [](Registers& r, std::string&) {
        void* raw = nullptr;
        const int rc = pthread_join(reinterpret_cast<pthread_t>(r.x[0]), &raw);
        if (rc != 0) { r.x[0] = c11_threads_detail::kThrdError; return true; }
        if (r.x[1]) *reinterpret_cast<int*>(r.x[1]) = static_cast<int>(reinterpret_cast<intptr_t>(raw));
        r.x[0] = c11_threads_detail::kThrdSuccess;
        return true;
    });
    bind("thrd_exit", [](Registers& r, std::string&) {
        callbacks::finish_native_routine();
        r.x[30] = Rewriter::kReturn;
        return true;
    });
    imports["call_once"] = imports.at("pthread_once");
    bind("tss_create", [](Registers& r, std::string&) {
        const int rc = create_guest_tls_key(r.x[1], reinterpret_cast<unsigned*>(r.x[0]));
        r.x[0] = rc == 0 ? c11_threads_detail::kThrdSuccess : c11_threads_detail::kThrdError;
        return true;
    });
    bind("tss_delete", [](Registers& r, std::string&) {
        (void)delete_guest_tls_key(unsigned(r.x[0]));
        return true;
    });
    imports["tss_get"] = imports.at("pthread_getspecific");
    bind("tss_set", [&engine](Registers& r, std::string&) {
        const int rc = set_guest_tls_value(engine, unsigned(r.x[0]), r.x[1]);
        r.x[0] = rc == 0 ? c11_threads_detail::kThrdSuccess : c11_threads_detail::kThrdError;
        return true;
    });
}
}  // namespace artlet::guest::a64
