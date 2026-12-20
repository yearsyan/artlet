#include "guest/abi/bionic_pthread.hpp"
#include "guest/abi/bionic_system.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/libdl.hpp"
#include "guest/abi/bionic_mutex.hpp"

#include <errno.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "guest/abi/guest_tls.hpp"
#include "guest/guest_loader.hpp"

namespace artlet::guest {

namespace {

// ----------------------------------------------------------------------------
// Bionic LP64 pthread constants & POD overlays (never cast Bionic bytes to glibc)
// ----------------------------------------------------------------------------

constexpr int kBionicCreateJoinable = 0;
constexpr int kBionicCreateDetached = 1;

constexpr uint32_t kBionicAttrMagic = 0xDB477201u;

struct BionicPthreadAttr {
    uint32_t magic;
    int32_t detach_state;
    size_t stack_size;
    size_t guard_size;
    void* stack_base;
    int32_t sched_policy;
    int32_t sched_priority;
};

static_assert(sizeof(BionicPthreadAttr) <= 56, "Must fit inside Bionic LP64 pthread_attr_t (56B)");

struct BionicCondAttr {
    int32_t clock_id;
    int32_t pshared;
};

static_assert(sizeof(BionicCondAttr) <= 8, "Must fit inside Bionic LP64 pthread_condattr_t (8B)");

struct BionicRwlockAttr {
    int32_t pshared;
    int32_t reserved;
};

static_assert(sizeof(BionicRwlockAttr) <= 8, "Must fit inside Bionic LP64 pthread_rwlockattr_t (8B)");

extern "C" int bionic_pthread_mutex_timedlock(void* guest_mutex, const struct timespec* abstime) {
    if (!guest_mutex || !abstime) return EINVAL;
    auto hm = get_or_create_host_mutex(guest_mutex);
    return ::pthread_mutex_timedlock(&hm->native, abstime);
}

// ----------------------------------------------------------------------------
// Address-keyed pthread_cond_t registry (supports PTHREAD_COND_INITIALIZER & clockid)
// ----------------------------------------------------------------------------

struct HostCond {
    pthread_cond_t native{};
    clockid_t clock_id = CLOCK_REALTIME;
    bool initialized = false;

    ~HostCond() {
        if (initialized) {
            ::pthread_cond_destroy(&native);
        }
    }
};

std::mutex g_cond_reg_mu;
std::unordered_map<const void*, std::shared_ptr<HostCond>> g_cond_reg;

std::shared_ptr<HostCond> get_or_create_host_cond(void* guest_cond) {
    std::lock_guard<std::mutex> lock(g_cond_reg_mu);
    auto it = g_cond_reg.find(guest_cond);
    if (it != g_cond_reg.end()) {
        return it->second;
    }
    auto hc = std::make_shared<HostCond>();
    if (::pthread_cond_init(&hc->native, nullptr) == 0) {
        hc->initialized = true;
    }
    g_cond_reg.emplace(guest_cond, hc);
    return hc;
}

extern "C" int bionic_pthread_condattr_init(void* guest_attr) {
    if (!guest_attr) return EINVAL;
    BionicCondAttr a{};
    a.clock_id = CLOCK_REALTIME;
    a.pshared = 0;
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_condattr_destroy(void* guest_attr) {
    if (!guest_attr) return EINVAL;
    std::memset(guest_attr, 0, sizeof(BionicCondAttr));
    return 0;
}

extern "C" int bionic_pthread_condattr_setclock(void* guest_attr, clockid_t clock_id) {
    if (!guest_attr) return EINVAL;
    if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC) {
        return EINVAL;
    }
    BionicCondAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    a.clock_id = static_cast<int32_t>(clock_id);
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_condattr_getclock(const void* guest_attr, clockid_t* clock_id) {
    if (!guest_attr || !clock_id) return EINVAL;
    BionicCondAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    *clock_id = static_cast<clockid_t>(a.clock_id);
    return 0;
}

extern "C" int bionic_pthread_condattr_setpshared(void* guest_attr, int pshared) {
    if (!guest_attr) return EINVAL;
    BionicCondAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    a.pshared = pshared;
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_condattr_getpshared(const void* guest_attr, int* pshared) {
    if (!guest_attr || !pshared) return EINVAL;
    BionicCondAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    *pshared = a.pshared;
    return 0;
}

extern "C" int bionic_pthread_cond_init(void* guest_cond, const void* guest_attr) {
    if (!guest_cond) return EINVAL;
    clockid_t clk = CLOCK_REALTIME;
    if (guest_attr) {
        BionicCondAttr a{};
        std::memcpy(&a, guest_attr, sizeof(a));
        if (a.clock_id == CLOCK_MONOTONIC || a.clock_id == CLOCK_REALTIME) {
            clk = static_cast<clockid_t>(a.clock_id);
        }
    }
    pthread_condattr_t hattr;
    ::pthread_condattr_init(&hattr);
    ::pthread_condattr_setclock(&hattr, clk);

    auto hc = std::make_shared<HostCond>();
    hc->clock_id = clk;
    int rc = ::pthread_cond_init(&hc->native, &hattr);
    ::pthread_condattr_destroy(&hattr);
    if (rc == 0) {
        hc->initialized = true;
        std::lock_guard<std::mutex> lock(g_cond_reg_mu);
        g_cond_reg[guest_cond] = std::move(hc);
    }
    return rc;
}

extern "C" int bionic_pthread_cond_destroy(void* guest_cond) {
    if (!guest_cond) return EINVAL;
    std::lock_guard<std::mutex> lock(g_cond_reg_mu);
    g_cond_reg.erase(guest_cond);
    return 0;
}

extern "C" int bionic_pthread_cond_signal(void* guest_cond) {
    if (!guest_cond) return EINVAL;
    auto hc = get_or_create_host_cond(guest_cond);
    return ::pthread_cond_signal(&hc->native);
}

extern "C" int bionic_pthread_cond_broadcast(void* guest_cond) {
    if (!guest_cond) return EINVAL;
    auto hc = get_or_create_host_cond(guest_cond);
    return ::pthread_cond_broadcast(&hc->native);
}

extern "C" int bionic_pthread_cond_wait(void* guest_cond, void* guest_mutex) {
    if (!guest_cond || !guest_mutex) return EINVAL;
    auto hc = get_or_create_host_cond(guest_cond);
    auto hm = get_or_create_host_mutex(guest_mutex);
    return ::pthread_cond_wait(&hc->native, &hm->native);
}

extern "C" int bionic_pthread_cond_timedwait(void* guest_cond,
                                             void* guest_mutex,
                                             const struct timespec* abstime) {
    if (!guest_cond || !guest_mutex || !abstime) return EINVAL;
    auto hc = get_or_create_host_cond(guest_cond);
    auto hm = get_or_create_host_mutex(guest_mutex);
    return ::pthread_cond_timedwait(&hc->native, &hm->native, abstime);
}

extern "C" int bionic_pthread_cond_clockwait(void* guest_cond,
                                             void* guest_mutex,
                                             clockid_t clock_id,
                                             const struct timespec* abstime) {
    if (!guest_cond || !guest_mutex || !abstime) return EINVAL;
    auto hc = get_or_create_host_cond(guest_cond);
    auto hm = get_or_create_host_mutex(guest_mutex);
    return ::pthread_cond_clockwait(&hc->native, &hm->native, clock_id, abstime);
}

extern "C" int bionic_pthread_cond_timedwait_monotonic_np(void* guest_cond,
                                                          void* guest_mutex,
                                                          const struct timespec* abstime) {
    return bionic_pthread_cond_clockwait(guest_cond, guest_mutex, CLOCK_MONOTONIC, abstime);
}

// ----------------------------------------------------------------------------
// Address-keyed pthread_rwlock_t registry (supports PTHREAD_RWLOCK_INITIALIZER)
// ----------------------------------------------------------------------------

struct HostRwlock {
    pthread_rwlock_t native{};
    bool initialized = false;

    ~HostRwlock() {
        if (initialized) {
            ::pthread_rwlock_destroy(&native);
        }
    }
};

std::mutex g_rwlock_reg_mu;
std::unordered_map<const void*, std::shared_ptr<HostRwlock>> g_rwlock_reg;

std::shared_ptr<HostRwlock> get_or_create_host_rwlock(void* guest_rw) {
    std::lock_guard<std::mutex> lock(g_rwlock_reg_mu);
    auto it = g_rwlock_reg.find(guest_rw);
    if (it != g_rwlock_reg.end()) {
        return it->second;
    }
    auto hr = std::make_shared<HostRwlock>();
    if (::pthread_rwlock_init(&hr->native, nullptr) == 0) {
        hr->initialized = true;
    }
    g_rwlock_reg.emplace(guest_rw, hr);
    return hr;
}

extern "C" int bionic_pthread_rwlockattr_init(void* guest_attr) {
    if (!guest_attr) return EINVAL;
    BionicRwlockAttr a{};
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_rwlockattr_destroy(void* guest_attr) {
    if (!guest_attr) return EINVAL;
    std::memset(guest_attr, 0, sizeof(BionicRwlockAttr));
    return 0;
}

extern "C" int bionic_pthread_rwlockattr_setpshared(void* guest_attr, int pshared) {
    if (!guest_attr) return EINVAL;
    BionicRwlockAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    a.pshared = pshared;
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_rwlockattr_getpshared(const void* guest_attr, int* pshared) {
    if (!guest_attr || !pshared) return EINVAL;
    BionicRwlockAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    *pshared = a.pshared;
    return 0;
}

extern "C" int bionic_pthread_rwlock_init(void* guest_rw, const void* /*guest_attr*/) {
    if (!guest_rw) return EINVAL;
    auto hr = std::make_shared<HostRwlock>();
    int rc = ::pthread_rwlock_init(&hr->native, nullptr);
    if (rc == 0) {
        hr->initialized = true;
        std::lock_guard<std::mutex> lock(g_rwlock_reg_mu);
        g_rwlock_reg[guest_rw] = std::move(hr);
    }
    return rc;
}

extern "C" int bionic_pthread_rwlock_destroy(void* guest_rw) {
    if (!guest_rw) return EINVAL;
    std::lock_guard<std::mutex> lock(g_rwlock_reg_mu);
    g_rwlock_reg.erase(guest_rw);
    return 0;
}

extern "C" int bionic_pthread_rwlock_rdlock(void* guest_rw) {
    if (!guest_rw) return EINVAL;
    auto hr = get_or_create_host_rwlock(guest_rw);
    return ::pthread_rwlock_rdlock(&hr->native);
}

extern "C" int bionic_pthread_rwlock_tryrdlock(void* guest_rw) {
    if (!guest_rw) return EINVAL;
    auto hr = get_or_create_host_rwlock(guest_rw);
    return ::pthread_rwlock_tryrdlock(&hr->native);
}

extern "C" int bionic_pthread_rwlock_timedrdlock(void* guest_rw, const struct timespec* abstime) {
    if (!guest_rw || !abstime) return EINVAL;
    auto hr = get_or_create_host_rwlock(guest_rw);
    return ::pthread_rwlock_timedrdlock(&hr->native, abstime);
}

extern "C" int bionic_pthread_rwlock_wrlock(void* guest_rw) {
    if (!guest_rw) return EINVAL;
    auto hr = get_or_create_host_rwlock(guest_rw);
    return ::pthread_rwlock_wrlock(&hr->native);
}

extern "C" int bionic_pthread_rwlock_trywrlock(void* guest_rw) {
    if (!guest_rw) return EINVAL;
    auto hr = get_or_create_host_rwlock(guest_rw);
    return ::pthread_rwlock_trywrlock(&hr->native);
}

extern "C" int bionic_pthread_rwlock_timedwrlock(void* guest_rw, const struct timespec* abstime) {
    if (!guest_rw || !abstime) return EINVAL;
    auto hr = get_or_create_host_rwlock(guest_rw);
    return ::pthread_rwlock_timedwrlock(&hr->native, abstime);
}

extern "C" int bionic_pthread_rwlock_unlock(void* guest_rw) {
    if (!guest_rw) return EINVAL;
    auto hr = get_or_create_host_rwlock(guest_rw);
    return ::pthread_rwlock_unlock(&hr->native);
}

// ----------------------------------------------------------------------------
// Bionic pthread_attr_t & pthread_create / join / detach / getattr_np
// ----------------------------------------------------------------------------

extern "C" int bionic_pthread_attr_init(void* guest_attr) {
    if (!guest_attr) return EINVAL;
    BionicPthreadAttr a{};
    a.magic = kBionicAttrMagic;
    a.detach_state = kBionicCreateJoinable;
    a.stack_size = 0;
    a.guard_size = 4096;
    a.stack_base = nullptr;
    a.sched_policy = 0;
    a.sched_priority = 0;
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_attr_destroy(void* guest_attr) {
    if (!guest_attr) return EINVAL;
    std::memset(guest_attr, 0, sizeof(BionicPthreadAttr));
    return 0;
}

extern "C" int bionic_pthread_attr_setdetachstate(void* guest_attr, int state) {
    if (!guest_attr) return EINVAL;
    if (state != kBionicCreateJoinable && state != kBionicCreateDetached) return EINVAL;
    BionicPthreadAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    a.detach_state = state;
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_attr_getdetachstate(const void* guest_attr, int* state) {
    if (!guest_attr || !state) return EINVAL;
    BionicPthreadAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    *state = a.detach_state;
    return 0;
}

extern "C" int bionic_pthread_attr_setstacksize(void* guest_attr, size_t stacksize) {
    if (!guest_attr || stacksize < 16384) return EINVAL;
    BionicPthreadAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    a.stack_size = stacksize;
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_attr_getstacksize(const void* guest_attr, size_t* stacksize) {
    if (!guest_attr || !stacksize) return EINVAL;
    BionicPthreadAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    *stacksize = a.stack_size > 0 ? a.stack_size : (1024u * 1024u);
    return 0;
}

extern "C" int bionic_pthread_attr_setguardsize(void* guest_attr, size_t guardsize) {
    if (!guest_attr) return EINVAL;
    BionicPthreadAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    a.guard_size = guardsize;
    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

extern "C" int bionic_pthread_attr_getguardsize(const void* guest_attr, size_t* guardsize) {
    if (!guest_attr || !guardsize) return EINVAL;
    BionicPthreadAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    *guardsize = a.guard_size;
    return 0;
}

extern "C" int bionic_pthread_attr_getstack(const void* guest_attr,
                                            void** stackaddr,
                                            size_t* stacksize) {
    if (!guest_attr || !stackaddr || !stacksize) return EINVAL;
    BionicPthreadAttr a{};
    std::memcpy(&a, guest_attr, sizeof(a));
    *stackaddr = a.stack_base;
    *stacksize = a.stack_size;
    return 0;
}

extern "C" int bionic_pthread_getattr_np(pthread_t thread, void* guest_attr) {
    if (!guest_attr) return EINVAL;
    pthread_attr_t hattr;
    int rc = ::pthread_getattr_np(thread, &hattr);
    if (rc != 0) return rc;

    BionicPthreadAttr a{};
    a.magic = kBionicAttrMagic;
    int hdetach = PTHREAD_CREATE_JOINABLE;
    ::pthread_attr_getdetachstate(&hattr, &hdetach);
    a.detach_state = (hdetach == PTHREAD_CREATE_DETACHED) ? kBionicCreateDetached
                                                          : kBionicCreateJoinable;
    ::pthread_attr_getstack(&hattr, &a.stack_base, &a.stack_size);
    ::pthread_attr_getguardsize(&hattr, &a.guard_size);
    ::pthread_attr_destroy(&hattr);

    std::memcpy(guest_attr, &a, sizeof(a));
    return 0;
}

struct ThreadStartPayload {
    void* (*start_routine)(void*);
    void* arg;
    dl::Lease lease;
};

std::mutex g_tid_reg_mu;
std::unordered_map<pthread_t, pid_t> g_tid_reg;

void unregister_thread_tid(void* /*arg*/) {
    std::lock_guard<std::mutex> lock(g_tid_reg_mu);
    g_tid_reg.erase(::pthread_self());
}

void* guest_pthread_trampoline(void* raw) {
    auto* payload = static_cast<ThreadStartPayload*>(raw);
    void* (*fn)(void*) = payload->start_routine;
    void* arg = payload->arg;
    auto lease = std::move(payload->lease);
    delete payload;

    {
        std::lock_guard<std::mutex> lock(g_tid_reg_mu);
        g_tid_reg[::pthread_self()] = static_cast<pid_t>(::syscall(SYS_gettid));
    }

    void* ret = nullptr;
    callbacks::begin_thread();
    pthread_cleanup_push(&unregister_thread_tid, nullptr);
    ret = fn(arg);
    callbacks::finish_native_routine();
    pthread_cleanup_pop(1);
    return ret;
}

extern "C" int bionic_pthread_create(pthread_t* thread,
                                     const void* guest_attr,
                                     void* (*start_routine)(void*),
                                     void* arg) {
    if (!thread || !start_routine) return EINVAL;
    auto* payload = new ThreadStartPayload{start_routine, arg, dl::retain(uintptr_t(start_routine))};
    int rc = 0;
    if (!guest_attr) {
        rc = ::pthread_create(thread, nullptr, &guest_pthread_trampoline, payload);
    } else {
        BionicPthreadAttr a{};
        std::memcpy(&a, guest_attr, sizeof(a));
        pthread_attr_t hattr;
        ::pthread_attr_init(&hattr);
        if (a.magic == kBionicAttrMagic) {
            ::pthread_attr_setdetachstate(
                &hattr,
                a.detach_state == kBionicCreateDetached ? PTHREAD_CREATE_DETACHED
                                                        : PTHREAD_CREATE_JOINABLE);
            if (a.stack_size >= 16384) {
                size_t min_sz = static_cast<size_t>(::sysconf(_SC_THREAD_STACK_MIN));
                size_t sz = a.stack_size < min_sz ? min_sz : a.stack_size;
                ::pthread_attr_setstacksize(&hattr, sz);
            }
            if (a.guard_size > 0) {
                ::pthread_attr_setguardsize(&hattr, a.guard_size);
            }
        }
        rc = ::pthread_create(thread, &hattr, &guest_pthread_trampoline, payload);
        ::pthread_attr_destroy(&hattr);
    }
    if (rc != 0) {
        delete payload;
    }
    return rc;
}

extern "C" pid_t bionic_pthread_gettid_np(pthread_t thread) {
    if (::pthread_equal(thread, ::pthread_self())) {
        return static_cast<pid_t>(::syscall(SYS_gettid));
    }
    std::lock_guard<std::mutex> lock(g_tid_reg_mu);
    auto it = g_tid_reg.find(thread);
    if (it != g_tid_reg.end()) {
        return it->second;
    }
    return -1;
}

extern "C" int bionic_pthread_key_create(pthread_key_t* key, void (*dtor)(void*)) {
    if (!key) return EINVAL;
    if (dtor == nullptr &&
        GuestLoader::instance().is_go_runtime_pc(__builtin_return_address(0)) &&
        GuestTlsRegistry::instance().try_claim_go_tls_key(key)) {
        return 0;
    }
    int rc = ::pthread_key_create(key, dtor);
    if (!rc && dtor) dl::pin_address(uintptr_t(dtor));
    return rc;
}

extern "C" int bionic_pthread_key_delete(pthread_key_t key) {
    if (GuestTlsRegistry::instance().go_tls_is_ready() &&
        key == GuestTlsRegistry::instance().go_tls_reserved_key()) {
        return 0;
    }
    return ::pthread_key_delete(key);
}

extern "C" int bionic_pthread_atfork(void (*)(void), void (*)(void), void (*)(void)) {
    return 0;
}

}  // namespace

void register_bionic_pthread_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto ptr) {
        add(name, reinterpret_cast<void*>(ptr));
    };

    reg("pthread_self", &::pthread_self);
    reg("pthread_equal", &::pthread_equal);
    reg("pthread_once", &::pthread_once);
    reg("pthread_key_create", &bionic_pthread_key_create);
    reg("pthread_key_delete", &bionic_pthread_key_delete);
    reg("pthread_getspecific", &::pthread_getspecific);
    reg("pthread_setspecific", &::pthread_setspecific);
    reg("pthread_create", &bionic_pthread_create);
    reg("pthread_join", &::pthread_join);
    reg("pthread_detach", &::pthread_detach);
    reg("pthread_exit", +[](void* value) {
        callbacks::finish_native_routine();
        ::pthread_exit(value);
    });
    bionic_system::install_pthread_controls<false, bionic_pthread_gettid_np>(add);
    reg("pthread_gettid_np", &bionic_pthread_gettid_np);
    reg("pthread_getattr_np", &bionic_pthread_getattr_np);
    reg("pthread_atfork", &bionic_pthread_atfork);

    reg("pthread_attr_init", &bionic_pthread_attr_init);
    reg("pthread_attr_destroy", &bionic_pthread_attr_destroy);
    reg("pthread_attr_setdetachstate", &bionic_pthread_attr_setdetachstate);
    reg("pthread_attr_getdetachstate", &bionic_pthread_attr_getdetachstate);
    reg("pthread_attr_setstacksize", &bionic_pthread_attr_setstacksize);
    reg("pthread_attr_getstacksize", &bionic_pthread_attr_getstacksize);
    reg("pthread_attr_setguardsize", &bionic_pthread_attr_setguardsize);
    reg("pthread_attr_getguardsize", &bionic_pthread_attr_getguardsize);
    reg("pthread_attr_getstack", &bionic_pthread_attr_getstack);

    reg("pthread_mutexattr_init", &bionic_pthread_mutexattr_init);
    reg("pthread_mutexattr_destroy", &bionic_pthread_mutexattr_destroy);
    reg("pthread_mutexattr_settype", &bionic_pthread_mutexattr_settype);
    reg("pthread_mutexattr_gettype", &bionic_pthread_mutexattr_gettype);
    reg("pthread_mutexattr_setpshared", &bionic_pthread_mutexattr_setpshared);
    reg("pthread_mutexattr_getpshared", &bionic_pthread_mutexattr_getpshared);
    reg("pthread_mutex_init", &bionic_pthread_mutex_init);
    reg("pthread_mutex_destroy", &bionic_pthread_mutex_destroy);
    reg("pthread_mutex_lock", &bionic_pthread_mutex_lock);
    reg("pthread_mutex_trylock", &bionic_pthread_mutex_trylock);
    reg("pthread_mutex_timedlock", &bionic_pthread_mutex_timedlock);
    reg("pthread_mutex_unlock", &bionic_pthread_mutex_unlock);

    reg("pthread_condattr_init", &bionic_pthread_condattr_init);
    reg("pthread_condattr_destroy", &bionic_pthread_condattr_destroy);
    reg("pthread_condattr_setclock", &bionic_pthread_condattr_setclock);
    reg("pthread_condattr_getclock", &bionic_pthread_condattr_getclock);
    reg("pthread_condattr_setpshared", &bionic_pthread_condattr_setpshared);
    reg("pthread_condattr_getpshared", &bionic_pthread_condattr_getpshared);
    reg("pthread_cond_init", &bionic_pthread_cond_init);
    reg("pthread_cond_destroy", &bionic_pthread_cond_destroy);
    reg("pthread_cond_signal", &bionic_pthread_cond_signal);
    reg("pthread_cond_broadcast", &bionic_pthread_cond_broadcast);
    reg("pthread_cond_wait", &bionic_pthread_cond_wait);
    reg("pthread_cond_timedwait", &bionic_pthread_cond_timedwait);
    reg("pthread_cond_clockwait", &bionic_pthread_cond_clockwait);
    reg("pthread_cond_timedwait_monotonic_np", &bionic_pthread_cond_timedwait_monotonic_np);

    reg("pthread_rwlockattr_init", &bionic_pthread_rwlockattr_init);
    reg("pthread_rwlockattr_destroy", &bionic_pthread_rwlockattr_destroy);
    reg("pthread_rwlockattr_setpshared", &bionic_pthread_rwlockattr_setpshared);
    reg("pthread_rwlockattr_getpshared", &bionic_pthread_rwlockattr_getpshared);
    reg("pthread_rwlock_init", &bionic_pthread_rwlock_init);
    reg("pthread_rwlock_destroy", &bionic_pthread_rwlock_destroy);
    reg("pthread_rwlock_rdlock", &bionic_pthread_rwlock_rdlock);
    reg("pthread_rwlock_tryrdlock", &bionic_pthread_rwlock_tryrdlock);
    reg("pthread_rwlock_timedrdlock", &bionic_pthread_rwlock_timedrdlock);
    reg("pthread_rwlock_wrlock", &bionic_pthread_rwlock_wrlock);
    reg("pthread_rwlock_trywrlock", &bionic_pthread_rwlock_trywrlock);
    reg("pthread_rwlock_timedwrlock", &bionic_pthread_rwlock_timedwrlock);
    reg("pthread_rwlock_unlock", &bionic_pthread_rwlock_unlock);
}

}  // namespace artlet::guest
