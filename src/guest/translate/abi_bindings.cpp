#include "guest/proc_maps.hpp"
#include "guest/libdl.hpp"
#include "platform/virtual_files.hpp"
#include "platform/app_paths.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"
#include "guest/compatibility.hpp"
#include "guest/shell_hooks.hpp"
#include "guest/abi/arm64_atexit.hpp"
#include "guest/abi/bionic_ctype.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/ndk/ndk_apis.hpp"
#include "graphics/webview_functor.hpp"
#include <ifaddrs.h>
#include <net/if.h>
#include <fnmatch.h>
#include <libgen.h>
#undef basename
#include <fenv.h>
#include "guest/abi/bionic_netdb.hpp"
#include "guest/translate/jni_bridge.hpp"
#include <arpa/inet.h>
#include <malloc.h>
#include <netdb.h>
#include <poll.h>
#include <pwd.h>
#include "guest/abi/bionic_sem.hpp"
#include <sys/resource.h>
#include <sys/vfs.h>
#include <termios.h>
#include <utime.h>
#include "guest/abi/arm64_zlib.hpp"
#include "guest/abi/bionic_system.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_iconv.hpp"
#include "guest/abi/bionic_timer.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/abi/bionic_dns.hpp"
#include "guest/abi/bionic_pipe.hpp"
#include "guest/abi/bionic_trace.hpp"
#include "guest/abi/arm64_stdio.hpp"
#include "guest/abi/bionic_walk.hpp"
#include "guest/abi/arm64_libm.hpp"
#include "guest/abi/arm64_libc.hpp"
#include "guest/abi/arm64_libc_ext.hpp"
#include "guest/abi/arm64_c11_threads.hpp"
#include "guest/abi/arm64_log.hpp"
#include "guest/abi/bionic_regex.hpp"
#include "guest/translate/abi_bindings.hpp"
#include "guest/abi/guest_process.hpp"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <locale.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/uio.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "guest/abi/bionic_libc_ext.hpp"
#include "guest/abi/guest_tls.hpp"
#include "guest/translate/aarch64_elf_loader.hpp"
#include "guest/translate/aapcs64.hpp"
#include "guest/translate/dynarmic_engine.hpp"
#include "guest/translate/host_closure.hpp"
#include "guest/translate/raw_syscall_aarch64.hpp"
#include "guest/translate/stub_arena.hpp"
#include "platform/pal.hpp"
#include "platform/system_properties.hpp"

extern char** environ;

extern "C" {
__float128 strtof128(const char* nptr, char** endptr);
__float128 strtof128_l(const char* nptr, char** endptr, locale_t loc);
__float128 wcstof128(const wchar_t* nptr, wchar_t** endptr);
__float128 wcstof128_l(const wchar_t* nptr, wchar_t** endptr, locale_t loc);
}

namespace artlet::guest::translate {

namespace {

// ----------------------------------------------------------------------------
// Compile-time AAPCS64 -> Host C function binder (zero-boilerplate, type-safe)
// ----------------------------------------------------------------------------

struct A64Reader {
    const GuestThreadContext& ctx;
    size_t gr = 0;
    size_t vr = 0;
    uint64_t stack_ptr = 0;

    explicit A64Reader(const GuestThreadContext& c)
        : ctx(c), stack_ptr(strip_a64_tbi(c.sp())) {}

    uint64_t next_gpr() {
        if (gr < 8) return ctx.reg(gr++);
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(stack_ptr), sizeof(v));
        stack_ptr += 8;
        return v;
    }

    uint64_t next_vr_u64() {
        if (vr < 8) return ctx.vec(vr++)[0];
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(stack_ptr), sizeof(v));
        stack_ptr += 8;
        return v;
    }

    template <typename T>
    T read() {
        using D = std::decay_t<T>;
        if constexpr (std::is_same_v<D, float>) {
            return u32_to_f32(static_cast<uint32_t>(next_vr_u64()));
        } else if constexpr (std::is_same_v<D, double>) {
            return u64_to_f64(next_vr_u64());
        } else if constexpr (std::is_pointer_v<D>) {
            return reinterpret_cast<D>(strip_a64_tbi(next_gpr()));
        } else if constexpr (std::is_enum_v<D>) {
            return static_cast<D>(next_gpr());
        } else if constexpr (std::is_integral_v<D>) {
            return static_cast<D>(next_gpr());
        } else {
            static_assert(sizeof(D) == 0, "Unsupported AAPCS64 bound parameter type");
        }
    }
};

template <typename Ret>
void write_a64_ret(GuestThreadContext& ctx, Ret val) {
    using D = std::decay_t<Ret>;
    if constexpr (std::is_same_v<D, float>) {
        ctx.set_vec(0, {static_cast<uint64_t>(f32_to_u32(val)), 0});
    } else if constexpr (std::is_same_v<D, double>) {
        ctx.set_vec(0, {f64_to_u64(val), 0});
    } else if constexpr (std::is_pointer_v<D>) {
        ctx.set_reg(0, reinterpret_cast<uint64_t>(val));
    } else if constexpr (std::is_signed_v<D>) {
        ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(val)));
    } else {
        ctx.set_reg(0, static_cast<uint64_t>(val));
    }
}

template <typename... Args, size_t... Is>
std::tuple<std::decay_t<Args>...> read_tuple(A64Reader& r, std::index_sequence<Is...>) {
    std::tuple<std::decay_t<Args>...> t{};
    ((std::get<Is>(t) = r.read<Args>()), ...);
    return t;
}

template <typename Ret, typename... Args>
HostCallHandler bind_fn(Ret (*fn)(Args...)) {
    return [fn](GuestThreadContext& ctx) {
        A64Reader reader(ctx);
        auto args = read_tuple<Args...>(reader, std::index_sequence_for<Args...>{});
        if constexpr (std::is_void_v<Ret>) {
            std::apply(fn, args);
        } else {
            Ret r = std::apply(fn, args);
            write_a64_ret(ctx, r);
        }
    };
}

// ----------------------------------------------------------------------------
// Guest AArch64 __cxa_atexit / __cxa_finalize (invokes AArch64 destructors!)
// ----------------------------------------------------------------------------

Arm64AtExit destructors;

void a64_cxa_atexit_handler(GuestThreadContext& ctx) {
    ctx.set_reg(0, destructors.add(strip_a64_tbi(ctx.reg(0)), ctx.reg(1), ctx.reg(2)));
}

void run_a64_cxa_finalize_impl(uint64_t dso) {
    destructors.finalize(dso, [](uintptr_t pc, uintptr_t arg) {
        GuestThreadContext::current().invoke_u64(pc, arg);
        return true;
    });
}

void a64_cxa_finalize_handler(GuestThreadContext& ctx) {
    run_a64_cxa_finalize_impl(ctx.reg(0));
}

void a64_cxa_thread_atexit_impl_handler(GuestThreadContext& ctx) {
    ctx.register_guest_thread_atexit(strip_a64_tbi(ctx.reg(0)), ctx.reg(1), ctx.reg(2));
    ctx.set_reg(0, 0);
}

// ----------------------------------------------------------------------------
// Guest AArch64 setjmp / longjmp (saves/restores AArch64 callee-saved state in 256B jmp_buf)
// ----------------------------------------------------------------------------

struct A64JmpBuf {
    uint64_t magic;
    uint64_t owner_ctx;
    uint64_t invoke_token;
    uint64_t x19_to_x30[12];  // x19..x30 (x29=fp, x30=lr)
    uint64_t sp;
    uint64_t d8_to_d15[8];
    uint64_t save_mask_flag;
    uint64_t saved_sigmask;
};
static_assert(sizeof(A64JmpBuf) <= 256);
constexpr uint64_t kA64JmpBufMagic = 0x4136344A4D504246ull;  // "A64JMPBF"

void a64_setjmp_common(GuestThreadContext& ctx, bool save_mask) {
    auto* jb = reinterpret_cast<A64JmpBuf*>(strip_a64_tbi(ctx.reg(0)));
    if (!jb) {
        ctx.set_reg(0, 0);
        return;
    }
    jb->magic = kA64JmpBufMagic;
    jb->owner_ctx = reinterpret_cast<uint64_t>(&ctx);
    jb->invoke_token = ctx.current_invoke_token();
    for (size_t i = 0; i < 12; ++i) {
        jb->x19_to_x30[i] = ctx.reg(19 + i);
    }
    jb->sp = ctx.sp();
    for (size_t i = 0; i < 8; ++i) {
        jb->d8_to_d15[i] = ctx.vec(8 + i)[0];
    }
    jb->save_mask_flag = save_mask ? 1ull : 0ull;
    jb->saved_sigmask = 0;
    if (save_mask) {
        uint64_t bits = 0;
        if (aarch64_apply_sigprocmask(SIG_SETMASK, nullptr, &bits) == 0) {
            jb->saved_sigmask = bits;
        }
    }
    ctx.set_reg(0, 0);
}

void a64_longjmp_common(GuestThreadContext& ctx) {
    const auto* jb = reinterpret_cast<const A64JmpBuf*>(strip_a64_tbi(ctx.reg(0)));
    int val = static_cast<int>(ctx.reg(1));
    if (val == 0) val = 1;
    if (!jb || jb->magic != kA64JmpBufMagic) {
        std::fprintf(stderr, "[Artlet][ARM64] Corrupted AArch64 jmp_buf in longjmp\n");
        std::abort();
    }
    if (jb->owner_ctx != reinterpret_cast<uint64_t>(&ctx) ||
        jb->invoke_token != ctx.current_invoke_token()) {
        std::fprintf(stderr,
                     "[Artlet][ARM64] Unsupported cross-thread/cross-invocation AArch64 longjmp "
                     "(saved_token=%llu current_token=%llu)\n",
                     static_cast<unsigned long long>(jb->invoke_token),
                     static_cast<unsigned long long>(ctx.current_invoke_token()));
        std::abort();
    }
    if (jb->save_mask_flag) {
        aarch64_apply_sigprocmask(SIG_SETMASK, &jb->saved_sigmask, nullptr);
    }
    for (size_t i = 0; i < 12; ++i) {
        ctx.set_reg(19 + i, jb->x19_to_x30[i]);
    }
    ctx.set_sp(jb->sp);
    for (size_t i = 0; i < 8; ++i) {
        ctx.set_vec(8 + i, {jb->d8_to_d15[i], 0});
    }
    ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(val)));
    ctx.set_override_resume_pc(jb->x19_to_x30[11] /* saved LR (x30) */);
}

// ----------------------------------------------------------------------------
// Guest AArch64 pthread bridge (runs guest start_routine / once / key dtors in Dynarmic!)
// ----------------------------------------------------------------------------

struct A64PthreadStartPayload {
    uint64_t start_pc;
    uint64_t arg;
    dl::Lease lease;
};

void* a64_pthread_trampoline(void* raw) {
    auto* payload = static_cast<A64PthreadStartPayload*>(raw);
    const uint64_t pc = payload->start_pc;
    const uint64_t arg = payload->arg;
    auto lease = std::move(payload->lease);
    delete payload;

    callbacks::begin_thread(true);
    uint64_t ret = GuestThreadContext::current().invoke_u64(pc, arg);
    GuestThreadContext::current().finish_thread_routine();
    return reinterpret_cast<void*>(static_cast<uintptr_t>(ret));
}

// Address-mapped Bionic pthread_mutex_t / cond_t / rwlock_t / once_t / attr_t tables
// (matching Bionic LP64 sizes without touching glibc's larger/differently-laid-out structs).
struct A64PthreadAttr {
    pthread_attr_t host_attr{};
    bool has_guest_stack = false;
    void* stack_base = nullptr;
    size_t stack_size = 0;
};

std::mutex g_pt_mu;
std::unordered_map<uintptr_t, pthread_mutex_t*> g_mutexes;
std::unordered_map<uintptr_t, Arm64Condition*> g_conds;
std::unordered_map<uintptr_t, pthread_rwlock_t*> g_rwlocks;
std::unordered_map<uintptr_t, pthread_mutexattr_t*> g_mutexattrs;
std::unordered_map<uintptr_t, A64PthreadAttr*> g_attrs;

// Guest AArch64 pthread_key_t registry so key destructors always run via invoke_guest()
// inside ~GuestThreadContext() BEFORE Dynarmic JIT & guest stack tear down.
// Each slot carries a monotonic generation counter so deleted & recycled keys never inherit
// stale values from live threads.
struct A64PthreadKeySlot {
    bool in_use = false;
    uint64_t dtor_pc = 0;
    uint64_t generation = 0;
};
constexpr uint32_t kMaxA64PthreadKeys = 512;
A64PthreadKeySlot g_a64_keys[kMaxA64PthreadKeys]{};
uint64_t g_next_a64_key_gen = 1;

void drain_a64_pthread_key_dtors(GuestThreadContext& ctx) {
    auto& kv = ctx.pthread_key_values();
    for (int round = 0; round < 4; ++round) {
        std::vector<std::pair<uint64_t, uint64_t>> to_run;
        {
            std::lock_guard<std::mutex> lock(g_pt_mu);
            for (auto it = kv.begin(); it != kv.end();) {
                uint32_t k = it->first;
                const GuestPthreadKeyValue& entry = it->second;
                if (k == 0 || k >= kMaxA64PthreadKeys || !g_a64_keys[k].in_use ||
                    g_a64_keys[k].generation != entry.generation) {
                    it = kv.erase(it);
                    continue;
                }
                if (entry.value != 0 && g_a64_keys[k].dtor_pc != 0) {
                    to_run.emplace_back(g_a64_keys[k].dtor_pc, entry.value);
                    it = kv.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (to_run.empty()) break;
        for (const auto& [dtor_pc, val] : to_run) {
            ctx.invoke_u64(dtor_pc, val);
        }
    }
    kv.clear();
}

// Bionic pthread_mutex_t static initializer values (LP64: first int32 is type << 14).
constexpr int32_t kBionicMutexRecursive = 1;
constexpr int32_t kBionicMutexErrorcheck = 2;

pthread_mutex_t* get_or_init_mutex(uintptr_t guest_addr) {
    std::lock_guard<std::mutex> lock(g_pt_mu);
    if (auto it = g_mutexes.find(guest_addr); it != g_mutexes.end()) return it->second;
    auto* m = new pthread_mutex_t;
    pthread_mutexattr_t attr;
    ::pthread_mutexattr_init(&attr);
    int32_t raw_state = 0;
    std::memcpy(&raw_state, reinterpret_cast<const void*>(guest_addr), sizeof(raw_state));
    int kind = (raw_state >> 14) & 0x3;
    if (kind == kBionicMutexRecursive) {
        ::pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    } else if (kind == kBionicMutexErrorcheck) {
        ::pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
    }
    ::pthread_mutex_init(m, &attr);
    ::pthread_mutexattr_destroy(&attr);
    g_mutexes.emplace(guest_addr, m);
    return m;
}

// A thread holding this mutex can be waiting for a guest signal handler
// on the contender (for example, during a runtime suspend handshake).
// Host pthreads do not see the translator's pending signal queue.
int lock_guest_mutex(pthread_mutex_t* mutex) {
    int rc = ::pthread_mutex_trylock(mutex);
    if (rc != EBUSY) return rc;
    for (;;) {
        timespec tick{};
        ::clock_gettime(CLOCK_MONOTONIC, &tick);
        tick.tv_nsec += 20000000;
        if (tick.tv_nsec >= 1000000000) {
            ++tick.tv_sec;
            tick.tv_nsec -= 1000000000;
        }
        rc = ::pthread_mutex_clocklock(mutex, CLOCK_MONOTONIC, &tick);
        if (rc != ETIMEDOUT) return rc;
        // Dispatch while unlocked, then resume the original untimed lock.
        if (Arm64Signals::current().poll() && std::getenv("ARTLET_TRACE_SIGNALS"))
            std::fprintf(stderr, "[signal] resumed guest mutex wait after dispatch\n");
    }
}

Arm64Condition* get_or_init_cond(uintptr_t guest_addr) {
    std::lock_guard<std::mutex> lock(g_pt_mu);
    if (auto it = g_conds.find(guest_addr); it != g_conds.end()) return it->second;
    auto* c = new Arm64Condition;
    ::pthread_cond_init(&c->cv, nullptr);
    g_conds.emplace(guest_addr, c);
    return c;
}

pthread_rwlock_t* get_or_init_rwlock(uintptr_t guest_addr) {
    std::lock_guard<std::mutex> lock(g_pt_mu);
    if (auto it = g_rwlocks.find(guest_addr); it != g_rwlocks.end()) return it->second;
    auto* rw = new pthread_rwlock_t;
    ::pthread_rwlock_init(rw, nullptr);
    g_rwlocks.emplace(guest_addr, rw);
    return rw;
}

void a64_pthread_once_handler(GuestThreadContext& ctx) {
    auto* once_ctrl = reinterpret_cast<std::atomic<int32_t>*>(strip_a64_tbi(ctx.reg(0)));
    uint64_t init_pc = strip_a64_tbi(ctx.reg(1));
    if (!once_ctrl || !init_pc) {
        ctx.set_reg(0, EINVAL);
        return;
    }
    static std::mutex s_once_mu;
    if (once_ctrl->load(std::memory_order_acquire) == 2) {
        ctx.set_reg(0, 0);
        return;
    }
    std::unique_lock<std::mutex> lock(s_once_mu);
    if (once_ctrl->load(std::memory_order_acquire) != 2) {
        // Release lock while running guest init_routine so nested pthread_once never deadlocks.
        int32_t expected = 0;
        if (once_ctrl->compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            lock.unlock();
            ctx.invoke_u64(init_pc);
            once_ctrl->store(2, std::memory_order_release);
        } else {
            lock.unlock();
            while (once_ctrl->load(std::memory_order_acquire) != 2) {
                ::sched_yield();
            }
        }
    }
    ctx.set_reg(0, 0);
}

// ----------------------------------------------------------------------------
// Guest AArch64 Registry Map
// ----------------------------------------------------------------------------

std::unordered_map<std::string, AbiSymbolResolution> g_a64_symbols;
std::once_flag g_a64_abi_once;

void add_func(const char* name, HostCallHandler handler) {
    uint64_t stub_pc = StubArena::instance().allocate_stub(name, std::move(handler));
    g_a64_symbols[name] = AbiSymbolResolution{true, AbiSymbolKind::Function, stub_pc};
}

template <typename Ret, typename... Args>
void add_c(const char* name, Ret (*fn)(Args...)) {
    add_func(name, bind_fn(fn));
}

void add_obj(const char* name, void* addr) {
    g_a64_symbols[name] = AbiSymbolResolution{
        true, AbiSymbolKind::Object, reinterpret_cast<uint64_t>(addr)};
}

struct NdkResult { uint64_t gp, fp; };
extern "C" NdkResult artlet_ndk_call(void*, const uint64_t*, const uint64_t*);

struct IcuReplaceableCallbacks {
    void* length;
    void* char_at;
    void* char32_at;
    void* replace;
    void* extract;
    void* copy;
};

std::mutex g_ubidi_cb_mu;
std::unordered_map<void*, uint64_t> g_ubidi_guest_cb;

HostCallHandler ndk_handler(std::string_view name, void* fn) {
    const bool jni = ndk_uses_jni(name);
    const bool debug = name.find("DebugMessageCallback") != name.npos;
    const int looper_slot = ndk_looper_callback_slot(name);
    const bool looper = looper_slot >= 0;
    const bool choreographer = choreographer_callback(name);
    const bool vsync = name == "AChoreographer_postVsyncCallback";
    const auto simple_cb = ndk_simple_callback_spec(name);
    const bool ubidi_set_cb = (name == "ubidi_setClassCallback");
    const bool ubidi_get_cb = (name == "ubidi_getClassCallback");
    const bool utrans_cb = (name == "utrans_trans" || name == "utrans_transIncremental");
    const bool stack_args = name.starts_with("gl") || name == "res_mkquery" ||
                            name == "__res_nmkquery" || name == "ns_sprintrrf";
    return [=](GuestThreadContext& ctx) {
        uint64_t gp[15]{}, fp[8];
        for (size_t i = 0; i < 8; ++i) {
            gp[i] = ctx.reg(i);
            fp[i] = ctx.vec(i)[0];
        }
        if (jni) gp[0] = uintptr_t(JniArm64Bridge::instance().unwrap_guest_env(gp[0]));
        if (looper || debug || choreographer) {
            auto& cb = gp[looper ? looper_slot : choreographer ? 1 : 0];
            if (cb) dl::pin_address(strip_a64_tbi(cb));
            if (cb) cb = uintptr_t(HostClosurePool::instance().get_or_create(
                cb, HostClosureKind::CFunction, looper ? "IIIL" : debug ? "VIIIIILL" :
                                               vsync ? "VLL" : "VJL"));
        }
        if (simple_cb.slot >= 0) {
            auto& cb = gp[simple_cb.slot];
            if (cb) {
                dl::pin_address(strip_a64_tbi(cb));
                cb = uintptr_t(HostClosurePool::instance().get_or_create(
                    cb, HostClosureKind::CFunction, simple_cb.shorty));
            }
        }
        uint64_t saved_ubidi_guest_fn = 0;
        uint64_t prev_ubidi_guest_fn = 0;
        void* ubidi_ptr = nullptr;
        uint64_t* ubidi_old_fn_out = nullptr;
        if (ubidi_set_cb) {
            ubidi_ptr = reinterpret_cast<void*>(strip_a64_tbi(gp[0]));
            saved_ubidi_guest_fn = gp[1];
            ubidi_old_fn_out = reinterpret_cast<uint64_t*>(strip_a64_tbi(gp[3]));
            {
                std::lock_guard<std::mutex> lock(g_ubidi_cb_mu);
                auto it = g_ubidi_guest_cb.find(ubidi_ptr);
                if (it != g_ubidi_guest_cb.end()) prev_ubidi_guest_fn = it->second;
            }
            if (gp[1]) {
                dl::pin_address(strip_a64_tbi(gp[1]));
                gp[1] = uintptr_t(HostClosurePool::instance().get_or_create(
                    gp[1], HostClosureKind::CFunction, "ILI"));
            }
        } else if (ubidi_get_cb) {
            ubidi_ptr = reinterpret_cast<void*>(strip_a64_tbi(gp[0]));
            ubidi_old_fn_out = reinterpret_cast<uint64_t*>(strip_a64_tbi(gp[1]));
        }
        IcuReplaceableCallbacks wrapped_rep{};
        if (utrans_cb && gp[2]) {
            const auto* src = reinterpret_cast<const IcuReplaceableCallbacks*>(strip_a64_tbi(gp[2]));
            auto wrap_slot = [](void* p, const char* sig) -> void* {
                if (!p) return nullptr;
                uint64_t addr = reinterpret_cast<uint64_t>(p);
                dl::pin_address(strip_a64_tbi(addr));
                return HostClosurePool::instance().get_or_create(addr, HostClosureKind::CFunction, sig);
            };
            wrapped_rep.length = wrap_slot(src->length, "IL");
            wrapped_rep.char_at = wrap_slot(src->char_at, "CLI");
            wrapped_rep.char32_at = wrap_slot(src->char32_at, "ILI");
            wrapped_rep.replace = wrap_slot(src->replace, "VLIILI");
            wrapped_rep.extract = wrap_slot(src->extract, "VLIIL");
            wrapped_rep.copy = wrap_slot(src->copy, "VLIII");
            gp[2] = reinterpret_cast<uint64_t>(&wrapped_rep);
        }
        if (stack_args) {
            const auto base = uintptr_t(ctx.guest_stack_base());
            const auto end = base + ctx.guest_stack_size();
            const auto sp = ctx.sp();
            if (sp >= base && sp < end)
                std::memcpy(gp + 8, reinterpret_cast<void*>(sp), std::min<size_t>(end-sp, 56));
        }
        auto result = artlet_ndk_call(fn, gp, fp);
        if (ubidi_set_cb && ubidi_ptr) {
            auto* err = reinterpret_cast<const int32_t*>(strip_a64_tbi(gp[5]));
            if (!err || *err <= 0) {
                std::lock_guard<std::mutex> lock(g_ubidi_cb_mu);
                if (saved_ubidi_guest_fn) g_ubidi_guest_cb[ubidi_ptr] = saved_ubidi_guest_fn;
                else g_ubidi_guest_cb.erase(ubidi_ptr);
                if (ubidi_old_fn_out) *ubidi_old_fn_out = prev_ubidi_guest_fn;
            }
        } else if (ubidi_get_cb && ubidi_ptr && ubidi_old_fn_out) {
            std::lock_guard<std::mutex> lock(g_ubidi_cb_mu);
            auto it = g_ubidi_guest_cb.find(ubidi_ptr);
            if (it != g_ubidi_guest_cb.end()) *ubidi_old_fn_out = it->second;
        }
        ctx.set_reg(0, result.gp);
        ctx.set_vec(0, {result.fp, 0});
    };
}

AbiSymbolResolution gl_symbol(const char* name) {
    static std::mutex lock;
    static std::unordered_map<std::string, AbiSymbolResolution> cache;
    std::lock_guard guard(lock);
    if (auto it = cache.find(name); it != cache.end()) return it->second;
    auto* fn = resolve_ndk_gles_symbol(name);
    if (!fn) return {};
    auto pc = StubArena::instance().allocate_stub(name, ndk_handler(name, fn));
    return cache[name] = {true, AbiSymbolKind::Function, pc};
}

pid_t guest_thread_id(pthread_t thread) {
    if (::pthread_equal(thread, ::pthread_self())) return static_cast<pid_t>(::syscall(SYS_gettid));
    GuestThreadIdentity id{};
    return Arm64Engine::instance().lookup_thread_identity(thread, &id) ? id.tid : -1;
}

void register_ndk() {
    auto add = [](const char* name, void* fn) {
        add_func(name, ndk_handler(name, fn));
    };
    register_ndk_native_window_symbols(add);
    register_ndk_sensor_symbols(add);
    register_bionic_netdb_and_cred_symbols(add, true);
    Arm64Zlib<[](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c) {
        return GuestThreadContext::current().invoke_u64(pc, a, b, c);
    }>::install(add);
    add_func("gzprintf", [](GuestThreadContext& ctx) {
        ctx.set_reg(0, arm64_gzprintf(ctx.reg(0), ctx.reg(1), ctx.make_vararg_cursor(2, 0)));
    });
    add_func("gzvprintf", [](GuestThreadContext& ctx) {
        auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(2)));
        ctx.set_reg(0, arm64_gzprintf(ctx.reg(0), ctx.reg(1), Aapcs64ArgCursor(va)));
    });
    register_arm64_libm(add);
    struct DynarmicLibmCtx {
        GuestThreadContext& ctx;
        uint64_t x(int i) const { return ctx.reg(static_cast<size_t>(i)); }
        void set_x(int i, uint64_t v) { ctx.set_reg(static_cast<size_t>(i), v); }
        void* ptr(int i) const { return reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(static_cast<size_t>(i)))); }
        Arm64U128 q(int i) const {
            const auto v = ctx.vec(static_cast<size_t>(i));
            return {v[0], v[1]};
        }
        void set_q(int i, Arm64U128 u) { ctx.set_vec(static_cast<size_t>(i), {u.lo, u.hi}); }
        uint32_t fpcr() const { return ctx.fpcr(); }
        void set_fpcr(uint32_t v) { ctx.set_fpcr(v); }
        uint32_t fpsr() const { return ctx.fpsr(); }
        void set_fpsr(uint32_t v) { ctx.set_fpsr(v); }
    };
    register_arm64_libm_vectors<DynarmicLibmCtx>([](const char* name, auto fn) {
        add_func(name, [fn](GuestThreadContext& ctx) {
            DynarmicLibmCtx view{ctx};
            fn(view);
        });
    });
    register_arm64_libm_globals(add_obj);
    register_arm64_sigset_ops<[](int code) { errno = code; }>(add);
    register_ndk_android_symbols(add);
    register_ndk_icu_symbols(add);
    register_ndk_sync_symbols(add);
    register_ndk_nativehelper_symbols(add, +[](void* host_vm) -> void* {
        return JniArm64Bridge::instance().wrap_host_vm(host_vm);
    });
    register_ndk_system_api_symbols(add);
    register_ndk_activity_symbols(add);
    register_arm64_libc(add);
    bionic_system::Api<true, [](int code) { errno = code; }>::install(add);
    files::Api<true, [](int code) { errno = code; }>::install(add);
    charset::install<[](int code) { errno = code; }>(add);
    timers::Api<[](int code) { errno = code; }, [](uintptr_t pc, uintptr_t arg) {
        GuestThreadContext::current().invoke_u64(pc, arg);
    }>::install(add);
    constexpr auto set_error = [](int code) { errno = code; };
    constexpr auto invoke = [](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
        return int(GuestThreadContext::current().invoke_u64(pc, a, b, c, d));
    };
    walk::Api<set_error, invoke>::install(add);
    callbacks::Api<set_error, invoke>::install(add, add_obj);
    diagnostics::install(add, add_obj);
    pipes::install(add);
    dns::install_tables(add_obj);
    bionic_system::install_pthread_controls<true, guest_thread_id>(add);
    register_arm64_libc_ext<[](int code) { errno = code; }>(add);
    register_arm64_c11_and_pthread_ext(add);
    register_arm64_container_degrades<[](int code) { errno = code; }>(add);
    register_arm64_log(add);
    register_bionic_regex(add);
    register_ndk_audio_symbols(add, add_obj, AudioAbi::Arm64,
        [](void* fn) { return StubArena::instance().allocate_stub("OpenSL", ndk_handler("OpenSL", fn)); },
        [](uintptr_t pc, const AudioArgs& args, unsigned) {
            Aapcs64CallFrame frame{};
            frame.x = args;
            GuestThreadContext::current().invoke_guest(pc, frame);
        });
    register_ndk_aaudio_symbols(add, [](aaudio::Builder** out) {
        return aaudio::create(out,
            [](uintptr_t pc, uintptr_t stream, uintptr_t user, uintptr_t data, int32_t frames) {
                return int32_t(GuestThreadContext::current().invoke_u64(
                        pc, stream, user, data, uint32_t(frames)));
            },
            [](uintptr_t pc, uintptr_t stream, uintptr_t user, int32_t error) {
                GuestThreadContext::current().invoke_u64(pc, stream, user, uint32_t(error));
            });
    });
    register_bionic_globals(add_obj);
    register_ndk_shared_memory_symbols(add);
    register_ndk_media_drm_symbols(add);
    register_ndk_media_format_symbols(add, add_obj);
    register_ndk_media_codec_symbols(add);
    register_ndk_bitmap_symbols(add);
    register_ndk_egl_symbols(add);
    gfx::webview::register_guest(add, [](uintptr_t pc, uintptr_t state, int id, int event,
                                       const void* args) {
        GuestThreadContext::current().invoke_u64(pc, state, uint32_t(id), uint32_t(event),
                                                  reinterpret_cast<uintptr_t>(args));
    });
    register_ndk_vulkan_symbols([](const VulkanSymbol& symbol) {
        add_func(symbol.name, [symbol](GuestThreadContext& ctx) {
            VulkanArgs args{};
            for (size_t i = 0; i < 8; ++i) args.x[i] = ctx.reg(i);
            for (size_t i = 0; i < 3; ++i) args.fp[i] = uint32_t(ctx.vec(i)[0]);
            args.stack = reinterpret_cast<const uint64_t*>(strip_a64_tbi(ctx.sp()));
            uint64_t value = symbol.invoke(args);
            if (symbol.proc_address && value) {
                const auto* name = reinterpret_cast<const char*>(strip_a64_tbi(args.x[1]));
                value = AArch64AbiRegistry::instance().resolve(name).guest_address;
            }
            ctx.set_reg(0, value);
        });
    });
    add_func("eglGetProcAddress", [](GuestThreadContext& ctx) {
        const auto* name = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
        auto sym = name && (std::strncmp(name, "gl", 2) == 0 || std::strncmp(name, "egl", 3) == 0)
                ? AArch64AbiRegistry::instance().resolve(name) : AbiSymbolResolution{};
        ctx.set_reg(0, sym.found ? sym.guest_address : 0);
    });
}

// ----------------------------------------------------------------------------
// Bionic LP64 struct __sFILE / struct __sfileext ABI wrapper for guest FILE*
// ----------------------------------------------------------------------------
// Some Android NDK/commercial .so libraries statically link portions of Bionic's
// stdio (e.g. fflush/fseeko/fclose) while dynamically importing fopen/fwrite@LIBC.
// Returning a Bionic-layout 152-byte __sFILE + embedded __sfileext with guest-callable
// _close/_read/_seek/_write stubs ensures both dynamic host stdio and statically linked
// Bionic stdio inspect valid fields (e.g. _ext._base at +0x58, locking byte at +0x50).
struct alignas(16) BionicSFileExt {
    uint8_t* ub_base = nullptr;      // +0x00: _ub._base
    int32_t ub_size = 0;             // +0x08: _ub._size
    int32_t pad0 = 0;                // +0x0c
    uint8_t wcio[24]{};              // +0x10: _wcio
    uint8_t lock[40]{};              // +0x28: pthread_mutex_t _lock (LP64)
    uint8_t caller_handles_locking = 0;  // +0x50: 0 => skip inline flockfile
    uint8_t pad1[15]{};              // +0x51..+0x5f
};
static_assert(offsetof(BionicSFileExt, lock) == 0x28);
static_assert(offsetof(BionicSFileExt, caller_handles_locking) == 0x50);

struct alignas(8) BionicSFile {
    uint8_t* p = nullptr;            // +0x00: _p
    int32_t r = 0;                   // +0x08: _r
    int32_t w = 0;                   // +0x0c: _w
    int32_t flags = 0;               // +0x10: _flags (__SRD=4, __SWR=8, __SRW=0x10; never __SMBF=0x80)
    int32_t file = -1;               // +0x14: _file (fd)
    uint8_t* bf_base = nullptr;      // +0x18: _bf._base (NULL => host FILE* owns buffer)
    int32_t bf_size = 0;             // +0x20: _bf._size
    int32_t pad1 = 0;                // +0x24
    int32_t lbfsize = 0;             // +0x28: _lbfsize
    int32_t pad2 = 0;                // +0x2c
    void* cookie = nullptr;          // +0x30: _cookie
    uint64_t close_fn = 0;           // +0x38: _close (AArch64 stub PC)
    uint64_t read_fn = 0;            // +0x40: _read  (AArch64 stub PC)
    uint64_t seek_fn = 0;            // +0x48: _seek  (AArch64 stub PC)
    uint64_t write_fn = 0;           // +0x50: _write (AArch64 stub PC)
    BionicSFileExt* ext_base = nullptr;  // +0x58: _ext._base
    int32_t ext_size = 0;            // +0x60: _ext._size
    int32_t pad3 = 0;                // +0x64
    uint8_t* up = nullptr;           // +0x68: _up
    int32_t ur = 0;                  // +0x70: _ur
    uint8_t ubuf[3]{};               // +0x74: _ubuf[3]
    uint8_t nbuf[1]{};               // +0x77: _nbuf[1]
    uint8_t* lb_base = nullptr;      // +0x78: _lb._base (NULL => static fclose won't free)
    int32_t lb_size = 0;             // +0x80: _lb._size
    int32_t pad4 = 0;                // +0x84
    int32_t blksize = 0;             // +0x88: _blksize
    int32_t pad5 = 0;                // +0x8c
    int64_t offset = 0;              // +0x90: _offset
};
static_assert(sizeof(BionicSFile) == 152);
static_assert(offsetof(BionicSFile, flags) == 0x10);
static_assert(offsetof(BionicSFile, bf_base) == 0x18);
static_assert(offsetof(BionicSFile, cookie) == 0x30);
static_assert(offsetof(BionicSFile, close_fn) == 0x38);
static_assert(offsetof(BionicSFile, read_fn) == 0x40);
static_assert(offsetof(BionicSFile, seek_fn) == 0x48);
static_assert(offsetof(BionicSFile, write_fn) == 0x50);
static_assert(offsetof(BionicSFile, ext_base) == 0x58);
static_assert(offsetof(BionicSFile, lb_base) == 0x78);

struct alignas(16) GuestBionicFile {
    BionicSFile bionic{};
    BionicSFileExt ext{};
    std::atomic<FILE*> host_fp{nullptr};
    std::atomic<bool> in_use{false};
};

constexpr size_t kGuestFileChunkSlots = 64;
constexpr size_t kMaxGuestFileChunks = 1024;
struct alignas(64) GuestFileChunk {
    GuestBionicFile slots[kGuestFileChunkSlots];
};

std::mutex g_guest_file_mu;
std::atomic<GuestFileChunk*> g_guest_file_chunks[kMaxGuestFileChunks]{};
std::atomic<size_t> g_guest_file_chunk_count{0};
BionicSFileExt g_bionic_sF_ext[3]{};
uint64_t g_bionic_file_close_pc = 0;
uint64_t g_bionic_file_read_pc = 0;
uint64_t g_bionic_file_seek_pc = 0;
uint64_t g_bionic_file_write_pc = 0;

int32_t bionic_flags_for_mode(const char* mode) {
    constexpr int32_t kSrd = 0x0004;
    constexpr int32_t kSwr = 0x0008;
    constexpr int32_t kSrw = 0x0010;
    if (!mode || !*mode) return kSrd | kSwr | kSrw;
    const bool plus = std::strchr(mode, '+') != nullptr;
    if (plus) return kSrd | kSwr | kSrw;
    if (*mode == 'r') return kSrd;
    if (*mode == 'w' || *mode == 'a') return kSwr;
    return kSrd | kSwr | kSrw;
}

GuestBionicFile* find_guest_bionic_file(FILE* f) {
    if (!f) return nullptr;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(f);
    const size_t n = g_guest_file_chunk_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        auto* chunk = g_guest_file_chunks[i].load(std::memory_order_relaxed);
        if (!chunk) continue;
        const uintptr_t base = reinterpret_cast<uintptr_t>(&chunk->slots[0]);
        const uintptr_t end = base + sizeof(chunk->slots);
        if (addr >= base && addr < end) {
            const uintptr_t off = addr - base;
            if (off % sizeof(GuestBionicFile) == 0) {
                return reinterpret_cast<GuestBionicFile*>(addr);
            }
            return nullptr;
        }
    }
    return nullptr;
}

void init_bionic_file_slot(GuestBionicFile* slot, FILE* hf, const char* mode) {
    const int saved_errno = errno;
    const int fd = hf ? ::fileno(hf) : -1;
    errno = saved_errno;
    slot->ext = BionicSFileExt{};
    slot->bionic = BionicSFile{};
    slot->bionic.flags = bionic_flags_for_mode(mode);
    slot->bionic.file = fd;
    slot->bionic.cookie = slot;
    slot->bionic.close_fn = g_bionic_file_close_pc;
    slot->bionic.read_fn = g_bionic_file_read_pc;
    slot->bionic.seek_fn = g_bionic_file_seek_pc;
    slot->bionic.write_fn = g_bionic_file_write_pc;
    slot->bionic.ext_base = &slot->ext;
    slot->bionic.ext_size = static_cast<int32_t>(sizeof(BionicSFileExt));
    slot->host_fp.store(hf, std::memory_order_release);
}

FILE* wrap_guest_file(FILE* hf, const char* mode) {
    if (!hf) return nullptr;
    std::lock_guard<std::mutex> lock(g_guest_file_mu);
    const size_t n = g_guest_file_chunk_count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; ++i) {
        auto* chunk = g_guest_file_chunks[i].load(std::memory_order_relaxed);
        if (!chunk) continue;
        for (size_t j = 0; j < kGuestFileChunkSlots; ++j) {
            auto& slot = chunk->slots[j];
            if (!slot.in_use.load(std::memory_order_acquire) && slot.bionic.flags == 0) {
                init_bionic_file_slot(&slot, hf, mode);
                slot.in_use.store(true, std::memory_order_release);
                return reinterpret_cast<FILE*>(&slot.bionic);
            }
        }
    }
    if (n >= kMaxGuestFileChunks) return hf;
    auto* chunk = new GuestFileChunk();
    g_guest_file_chunks[n].store(chunk, std::memory_order_relaxed);
    g_guest_file_chunk_count.store(n + 1, std::memory_order_release);
    auto& slot = chunk->slots[0];
    init_bionic_file_slot(&slot, hf, mode);
    slot.in_use.store(true, std::memory_order_release);
    return reinterpret_cast<FILE*>(&slot.bionic);
}

FILE* unwrap_std_or_slot_cookie(void* cookie) {
    if (!cookie) return nullptr;
    auto* sF = reinterpret_cast<BionicSFile*>(bionic_sF_table());
    if (cookie == &sF[0]) return stdin;
    if (cookie == &sF[1]) return stdout;
    if (cookie == &sF[2]) return stderr;
    if (auto* slot = find_guest_bionic_file(reinterpret_cast<FILE*>(cookie))) {
        return slot->host_fp.load(std::memory_order_acquire);
    }
    return reinterpret_cast<FILE*>(cookie);
}

void init_bionic_stdio_stubs_and_sF() {
    auto& arena = StubArena::instance();
    g_bionic_file_close_pc = arena.allocate_stub("__artlet_bionic_file_close", [](GuestThreadContext& ctx) {
        void* cookie = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0)));
        if (auto* slot = find_guest_bionic_file(reinterpret_cast<FILE*>(cookie))) {
            FILE* hf = slot->host_fp.exchange(nullptr, std::memory_order_acq_rel);
            int rc = hf ? streams::close_file(hf) : 0;
            // Static Bionic fclose clears bionic.flags right after _close returns;
            // keep ext_base intact and mark !in_use so the slot recycles once flags==0.
            slot->in_use.store(false, std::memory_order_release);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
            return;
        }
        FILE* hf = unwrap_std_or_slot_cookie(cookie);
        int rc = hf ? streams::close_file(hf) : 0;
        ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
    });
    g_bionic_file_read_pc = arena.allocate_stub("__artlet_bionic_file_read", [](GuestThreadContext& ctx) {
        FILE* hf = unwrap_std_or_slot_cookie(reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0))));
        char* buf = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(1)));
        int n = static_cast<int>(ctx.reg(2));
        if (!hf || !buf || n < 0) {
            errno = EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(int64_t{-1}));
            return;
        }
        size_t got = std::fread(buf, 1, static_cast<size_t>(n), hf);
        int rc = (got == 0 && std::ferror(hf)) ? -1 : static_cast<int>(got);
        ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
    });
    g_bionic_file_write_pc = arena.allocate_stub("__artlet_bionic_file_write", [](GuestThreadContext& ctx) {
        FILE* hf = unwrap_std_or_slot_cookie(reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0))));
        const char* buf = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
        int n = static_cast<int>(ctx.reg(2));
        if (!hf || !buf || n < 0) {
            errno = EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(int64_t{-1}));
            return;
        }
        size_t put = std::fwrite(buf, 1, static_cast<size_t>(n), hf);
        std::fflush(hf);
        int rc = (put == 0 && n > 0 && std::ferror(hf)) ? -1 : static_cast<int>(put);
        ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
    });
    g_bionic_file_seek_pc = arena.allocate_stub("__artlet_bionic_file_seek", [](GuestThreadContext& ctx) {
        FILE* hf = unwrap_std_or_slot_cookie(reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0))));
        off_t off = static_cast<off_t>(ctx.reg(1));
        int whence = static_cast<int>(ctx.reg(2));
        if (!hf) {
            errno = EBADF;
            ctx.set_reg(0, static_cast<uint64_t>(int64_t{-1}));
            return;
        }
        std::fflush(hf);
        int64_t pos = (::fseeko(hf, off, whence) == 0) ? static_cast<int64_t>(::ftello(hf)) : -1;
        ctx.set_reg(0, static_cast<uint64_t>(pos));
    });

    auto* sF = reinterpret_cast<BionicSFile*>(bionic_sF_table());
    const int32_t std_flags[3] = {0x0004 /* __SRD */, 0x0008 /* __SWR */, 0x0008 /* __SWR */};
    for (int i = 0; i < 3; ++i) {
        g_bionic_sF_ext[i] = BionicSFileExt{};
        sF[i] = BionicSFile{};
        sF[i].flags = std_flags[i];
        sF[i].file = i;
        sF[i].cookie = &sF[i];
        sF[i].close_fn = g_bionic_file_close_pc;
        sF[i].read_fn = g_bionic_file_read_pc;
        sF[i].seek_fn = g_bionic_file_seek_pc;
        sF[i].write_fn = g_bionic_file_write_pc;
        sF[i].ext_base = &g_bionic_sF_ext[i];
        sF[i].ext_size = static_cast<int32_t>(sizeof(BionicSFileExt));
    }
}

// Small helper C wrappers for FILE* translation and fortify checks
FILE* host_file(FILE* f) {
    if (auto* slot = find_guest_bionic_file(f)) {
        return slot->host_fp.load(std::memory_order_acquire);
    }
    return bionic_to_host_file(f);
}
FILE* wrap_fopen(const char* path, const char* mode) {
    return wrap_guest_file(procfs::open_file(path, mode), mode);
}
FILE* wrap_fdopen(int fd, const char* mode) {
    return wrap_guest_file(::fdopen(fd, mode), mode);
}
FILE* wrap_freopen(const char* path, const char* mode, FILE* f) {
    if (auto* slot = find_guest_bionic_file(f)) {
        FILE* old_hf = slot->host_fp.load(std::memory_order_acquire);
        FILE* new_hf = std::freopen(path, mode, old_hf);
        if (!new_hf) {
            slot->host_fp.store(nullptr, std::memory_order_release);
            slot->bionic.flags = 0;
            slot->in_use.store(false, std::memory_order_release);
            return nullptr;
        }
        init_bionic_file_slot(slot, new_hf, mode);
        return f;
    }
    FILE* hf = bionic_to_host_file(f);
    FILE* new_hf = std::freopen(path, mode, hf);
    if (!new_hf) return nullptr;
    if (hf != f) return f;  // Reopened stdin/stdout/stderr placeholder in-place.
    return wrap_guest_file(new_hf, mode);
}
FILE* wrap_fmemopen(void* buf, size_t size, const char* mode) {
    return wrap_guest_file(::fmemopen(buf, size, mode), mode);
}
FILE* wrap_open_memstream(char** ptr, size_t* sizeloc) {
    return wrap_guest_file(::open_memstream(ptr, sizeloc), "w+");
}
FILE* wrap_open_wmemstream(wchar_t** ptr, size_t* sizeloc) {
    return wrap_guest_file(::open_wmemstream(ptr, sizeloc), "w+");
}
FILE* wrap_popen(const char* cmd, const char* mode) {
    return wrap_guest_file(artlet::guest::invoke_guest_popen(cmd, mode), mode);
}
int wrap_pclose(FILE* f) {
    if (auto* slot = find_guest_bionic_file(f)) {
        FILE* hf = slot->host_fp.exchange(nullptr, std::memory_order_acq_rel);
        slot->bionic.flags = 0;
        int rc = hf ? artlet::guest::invoke_guest_pclose(hf) : -1;
        slot->in_use.store(false, std::memory_order_release);
        return rc;
    }
    return artlet::guest::invoke_guest_pclose(host_file(f));
}
int wrap_fclose(FILE* f) {
    if (auto* slot = find_guest_bionic_file(f)) {
        FILE* hf = slot->host_fp.exchange(nullptr, std::memory_order_acq_rel);
        slot->bionic.flags = 0;
        int rc = hf ? streams::close_file(hf) : 0;
        slot->in_use.store(false, std::memory_order_release);
        return rc;
    }
    return streams::close_file(host_file(f));
}
size_t wrap_fread(void* p, size_t s, size_t n, FILE* f) { return std::fread(p, s, n, host_file(f)); }
size_t wrap_fwrite(const void* p, size_t s, size_t n, FILE* f) { return std::fwrite(p, s, n, host_file(f)); }
int wrap_fputc(int c, FILE* f) { return std::fputc(c, host_file(f)); }
int wrap_fputs(const char* s, FILE* f) { return std::fputs(s, host_file(f)); }
int wrap_fseek(FILE* f, long o, int w) { return std::fseek(host_file(f), o, w); }
long wrap_ftell(FILE* f) { return std::ftell(host_file(f)); }
int wrap_getc(FILE* f) { return ::getc(host_file(f)); }
int wrap_ungetc(int c, FILE* f) { return ::ungetc(c, host_file(f)); }
int wrap_fseeko(FILE* f, off_t o, int w) { return ::fseeko(host_file(f), o, w); }
off_t wrap_ftello(FILE* f) { return ::ftello(host_file(f)); }
void wrap_set_abort_msg(const char* msg) {
    if (msg) std::fprintf(stderr, "[Artlet][ARM64] android_set_abort_message: %s\n", msg);
}
size_t wrap_mb_cur_max() { return MB_CUR_MAX; }
locale_t wrap_newlocale(int mask, const char* locale, locale_t base) {
    if (!locale) {
        errno = EINVAL;
        return nullptr;
    }
    locale_t r = ::newlocale(mask, locale, base);
    if (!r) {
        if (std::strstr(locale, "UTF-8") || std::strstr(locale, "utf8") || locale[0] == '\0') {
            r = ::newlocale(mask, "C.UTF-8", base);
        }
        if (!r) r = ::newlocale(mask, "C", base);
    }
    return r;
}
void wrap_freelocale(locale_t loc) {
    if (!loc || loc == LC_GLOBAL_LOCALE) return;
    ::freelocale(loc);
}
char* wrap_setlocale(int category, const char* locale) {
    char* r = ::setlocale(category, locale);
    if (!r && locale) {
        if (std::strstr(locale, "UTF-8") || std::strstr(locale, "utf8") || locale[0] == '\0') {
            r = ::setlocale(category, "C.UTF-8");
        }
        if (!r) r = ::setlocale(category, "C");
    }
    return r;
}
long wrap_pathconf(const char* path, int name) {
    auto file = vfs::paths::resolve(AT_FDCWD, path);
    if (file.empty()) return -1;
    path = file.c_str();
    switch (name) {
        case 1: return ::pathconf(path, _PC_LINK_MAX);
        case 2: return ::pathconf(path, _PC_MAX_CANON);
        case 3: return ::pathconf(path, _PC_MAX_INPUT);
        case 4: return ::pathconf(path, _PC_NAME_MAX);
        case 5: return ::pathconf(path, _PC_PATH_MAX);
        case 6: return ::pathconf(path, _PC_PIPE_BUF);
        default: return ::pathconf(path, name);
    }
}
int* wrap_errno() { return &errno; }
int wrap_getpagesize() { return static_cast<int>(pal::page_size()); }
pid_t wrap_gettid() { return static_cast<pid_t>(::syscall(SYS_gettid)); }
uid_t wrap_getuid() { return static_cast<uid_t>(Arm64Engine::instance().logical_uid()); }
int wrap_api_level() { return static_cast<int>(Arm64Engine::instance().android_api_level()); }
void wrap_stack_chk_fail() {
    std::fprintf(stderr, "[Artlet][ARM64] Stack smashing detected in AArch64 Guest DSO\n");
    std::abort();
}
void* wrap_memcpy_chk(void* d, const void* s, size_t n, size_t dl) {
    if (n > dl) wrap_stack_chk_fail();
    return std::memcpy(d, s, n);
}
void* wrap_memmove_chk(void* d, const void* s, size_t n, size_t dl) {
    if (n > dl) wrap_stack_chk_fail();
    return std::memmove(d, s, n);
}
void* wrap_memset_chk(void* d, int c, size_t n, size_t dl) {
    if (n > dl) wrap_stack_chk_fail();
    return std::memset(d, c, n);
}
size_t wrap_strlen_chk(const char* s, size_t max_len) {
    size_t n = ::strnlen(s, max_len);
    if (n >= max_len) wrap_stack_chk_fail();
    return n;
}
char* wrap_strcpy_chk(char* d, const char* s, size_t dl) {
    size_t n = std::strlen(s) + 1;
    if (n > dl) wrap_stack_chk_fail();
    return static_cast<char*>(std::memcpy(d, s, n));
}
char* wrap_strcat_chk(char* d, const char* s, size_t dl) {
    size_t dlen = ::strnlen(d, dl);
    size_t slen = std::strlen(s);
    if (dlen + slen + 1 > dl) wrap_stack_chk_fail();
    std::memcpy(d + dlen, s, slen + 1);
    return d;
}
const char* wrap_strchr_chk(const char* s, int c, size_t s_len) {
    size_t n = ::strnlen(s, s_len);
    if (n >= s_len) wrap_stack_chk_fail();
    return std::strchr(s, c);
}
ssize_t wrap_read_chk(int fd, void* buf, size_t count, size_t buf_size) {
    if (count > buf_size) wrap_stack_chk_fail();
    return session::read(fd, buf, count);
}
int wrap_open_2(const char* path, int flags) {
    return procfs::open_at(AT_FDCWD, path, aarch64_open_flags_to_host(flags), 0);
}
int wrap_openat_2(int dirfd, const char* path, int flags) {
    return procfs::open_at(dirfd, path, aarch64_open_flags_to_host(flags), 0);
}
void wrap_setbuf(FILE* f, char* buf) {
    // Bionic BUFSIZ is 1024 vs glibc 8192; safely map non-null guest buffer to setvbuf(..., 1024).
    FILE* hf = host_file(f);
    if (!buf) {
        std::setvbuf(hf, nullptr, _IONBF, 0);
    } else {
        std::setvbuf(hf, buf, _IOFBF, 1024);
    }
}
size_t wrap_strlcpy(char* d, const char* s, size_t sz) {
    size_t slen = std::strlen(s);
    if (sz > 0) {
        size_t copy = slen < sz - 1 ? slen : sz - 1;
        std::memcpy(d, s, copy);
        d[copy] = '\0';
    }
    return slen;
}
size_t wrap_strlcat(char* d, const char* s, size_t sz) {
    size_t dlen = ::strnlen(d, sz);
    if (dlen == sz) return sz + std::strlen(s);
    return dlen + wrap_strlcpy(d + dlen, s, sz - dlen);
}
int wrap_sys_prop_get(const char* name, char* value) {
    if (!name || !value) return 0;
    value[0] = '\0';
    if (std::strcmp(name, "ro.product.cpu.abi") == 0) {
        std::strcpy(value, "arm64-v8a");
        return 9;
    }
    if (int n = artlet::platform::get_system_property(name, value); n > 0) {
        return n;
    }
    if (std::strcmp(name, "ro.build.version.sdk") == 0) {
        return std::snprintf(value, 92, "%u", Arm64Engine::instance().android_api_level());
    }
    return 0;
}
int wrap_register_atfork(void*, void*, void*, void*) { return 0; }
}  // namespace

AArch64AbiRegistry& AArch64AbiRegistry::instance() {
    static AArch64AbiRegistry* inst = new AArch64AbiRegistry();
    return *inst;
}

AArch64AbiRegistry::AArch64AbiRegistry() {
    register_all();
}

bool AArch64AbiRegistry::is_virtual_system_library(const std::string& soname) const {
    static const std::unordered_set<std::string> kVirtualLibs = {
        "libc.so",
        "libstdc++.so",
        "libm.so",
        "libdl.so",
        "libdl_android.so",
        "liblog.so",
        "libz.so",
        "libandroid.so",
        "libjnigraphics.so",
        "libEGL.so",
        "libvulkan.so",
        "libGLESv2.so",
        "libGLESv3.so", "libOpenSLES.so", "libaaudio.so",
        "libnativewindow.so", "libsync.so", "libnativehelper.so", "libicu.so",
        "libmediandk.so",
    };
    return kVirtualLibs.count(soname) > 0;
}

void AArch64AbiRegistry::register_all() {
    std::call_once(g_a64_abi_once, []() {
        init_bionic_stdio_stubs_and_sF();
        register_ndk();
        register_arm64_stdio_ext<host_file>([](const char* name, void* fn) {
            add_func(name, ndk_handler(name, fn));
        });
        add_c("accept", &resource_limits::accept_connection);
        add_c("accept4", &resource_limits::accept_flags);
        add_c("atof", &::atof);
        add_c("bind", &::bind);
        add_c("chmod", &vfs::paths::chmod);
        add_c("clock", &::clock);
        add_c("clock_getres", &::clock_getres);
        add_c("connect", &::connect);
        add_c("difftime", &::difftime);
        add_c("gmtime", &::gmtime);
        add_c("inet_addr", &::inet_addr);
        add_c("wcschr", +[](const wchar_t* s, wchar_t c) { return std::wcschr(s, c); });
        add_c("strpbrk", +[](const char* s, const char* accept) { return std::strpbrk(s, accept); });
        add_c("memrchr", +[](const void* s, int c, size_t n) { return ::memrchr(s, c, n); });
        add_c("fgetc", &wrap_getc);
        add_c("putchar", &::putchar);
        add_c("setvbuf", +[](FILE* f, char* b, int m, size_t n) { return ::setvbuf(host_file(f), b, m, n); });
        add_c("clock_nanosleep", &::clock_nanosleep);
        add_c("fnmatch", &::fnmatch);
        add_c("getpeername", &::getpeername);
        add_c("getsockname", &::getsockname);
        add_c("getsockopt", &::getsockopt);
        add_c("if_nametoindex", &::if_nametoindex);
        add_c("if_indextoname", &::if_indextoname);
        add_c("inotify_init", &::inotify_init);
        add_c("inotify_init1", &::inotify_init1);
        add_c("inotify_add_watch", &vfs::paths::watch);
        add_c("inotify_rm_watch", &::inotify_rm_watch);
        add_c("inet_ntop", &::inet_ntop);
        add_c("inet_pton", &::inet_pton);
        add_c("recvfrom", &::recvfrom);
        add_c("sendto", &::sendto);
        static_assert(sizeof(struct msghdr) == sizeof(BionicMsghdr));
        static_assert(sizeof(struct cmsghdr) == sizeof(BionicCmsghdr));
        add_c("recvmsg", &::recvmsg);
        add_c("sendmsg", &::sendmsg);
        add_c("recvmmsg", &::recvmmsg);
        add_c("sendmmsg", &::sendmmsg);
        add_c("socketpair", &resource_limits::socket_pair);
        add_c("gmtime_r", &::gmtime_r);
        add_c("strtok_r", &::strtok_r);
        add_c("strtok", &::strtok);
        add_c("listen", &::listen);
        add_c("memalign", &::memalign);
        add_c("poll", &session::poll);
        add_c("recv", &::recv);
        add_c("select", &::select);
        auto wrap_pselect = +[](int nfds, fd_set* rfds, fd_set* wfds, fd_set* efds,
                                const struct timespec* tmo, const uint64_t* bmask) -> int {
            sigset_t hmask{};
            sigset_t* pmask = nullptr;
            if (bmask) {
                sigemptyset(&hmask);
                for (int s = 1; s <= 64; ++s) {
                    if ((*bmask >> (s - 1)) & 1ull) sigaddset(&hmask, s);
                }
                pmask = &hmask;
            }
            return ::pselect(nfds, rfds, wfds, efds, tmo, pmask);
        };
        add_c("pselect", wrap_pselect);
        add_c("pselect64", wrap_pselect);
        // A Bionic semaphore occupies 16 bytes, half of glibc sem_t.
        // Use the same guest layout and futex operations as the native loader.
        register_bionic_sem_symbols([](const char* name, void* fn) {
            if (std::strcmp(name, "sem_wait") != 0) add_func(name, ndk_handler(name, fn));
            if (std::strcmp(name, "sem_timedwait") != 0) return;
            auto timed = reinterpret_cast<int (*)(void*, const timespec*)>(fn);
            add_func("sem_wait", [timed](GuestThreadContext& ctx) {
                auto* sem = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0)));
                int rc;
                for (;;) {
                    timespec until{};
                    clock_gettime(CLOCK_REALTIME, &until);
                    until.tv_nsec += 20000000;
                    if (until.tv_nsec >= 1000000000) {
                        ++until.tv_sec;
                        until.tv_nsec -= 1000000000;
                    }
                    rc = timed(sem, &until);
                    if (!rc || errno != ETIMEDOUT) break;
                    Arm64Signals::current().poll();
                }
                ctx.set_reg(0, rc);
            });
        });
        add_c("send", &::send);
        add_c("setenv", &::setenv);
        add_c("setsockopt", &::setsockopt);
        add_c("shutdown", &::shutdown);
        add_c("socket", &resource_limits::make_socket);
        add_c("statfs", &vfs::paths::fs_stat);
        add_c("statfs64", &vfs::paths::fs_stat);
        add_c("fstatfs", &::fstatfs);
        add_c("fstatfs64", &::fstatfs);
        add_c("getrusage", &::getrusage);
        add_c("malloc_usable_size", &::malloc_usable_size);
        add_c("strcasestr", static_cast<const char* (*)(const char*, const char*)>(&::strcasestr));
        add_c("strcoll", &::strcoll);
        add_c("strftime", &::strftime);
        add_c("strsep", &::strsep);
        add_c("strxfrm", &::strxfrm);
        add_c("unsetenv", &::unsetenv);
        add_c("utime", &::utime);
        add_c("utimes", &::utimes);
        add_c("wcscoll", &::wcscoll);
        add_c("wcsxfrm", &::wcsxfrm);
        add_c("writev", &resource_limits::writev);
        add_c("pthread_condattr_destroy", &::pthread_condattr_destroy);
        add_c("pthread_condattr_init", &::pthread_condattr_init);
        add_c("pthread_condattr_setclock", &::pthread_condattr_setclock);
        add_c("pthread_condattr_getclock", &::pthread_condattr_getclock);
        add_c("pthread_condattr_getpshared", &::pthread_condattr_getpshared);
        add_c("pthread_condattr_setpshared", &::pthread_condattr_setpshared);
        add_c("pthread_exit", +[](void* value) {
            GuestThreadContext::current().finish_thread_routine();
            ::pthread_exit(value);
        });
        add_c("feof", +[](FILE* f) { return feof(host_file(f)); });
        add_c("ferror", +[](FILE* f) { return ferror(host_file(f)); });
        add_c("clearerr", +[](FILE* f) { clearerr(host_file(f)); });
        add_c("fgets", +[](char* b,int n, FILE* f) { return fgets(b,n,host_file(f)); });
        add_c("div", +[](int a,int b) {
            const auto d = std::div(a,b);
            return uint32_t(d.quot) | (uint64_t(uint32_t(d.rem)) << 32);
        });
        auto wrap_sigaction = +[](unsigned sig, const Arm64Action* a, Arm64Action* old) {
            int rc = arm64_sigaction(sig, a, old);
            if (rc) errno = EINVAL;
            return rc;
        };
        add_c("sigaction", wrap_sigaction);
        add_c("sigaction64", wrap_sigaction);
        add_c("sigaltstack", +[](const Arm64AltStack* set, Arm64AltStack* old) {
            int rc = arm64_sigaltstack(set, old);
            if (rc) errno = rc;
            return rc ? -1 : 0;
        });
        add_c("signal", &arm64_signal);
        for (bool set : {false, true}) {
            add_func(set ? "pthread_attr_setschedparam" : "pthread_attr_getschedparam",
                     [set](GuestThreadContext& ctx) {
                auto* priority = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
                std::lock_guard guard(g_pt_mu);
                auto it = g_attrs.find(strip_a64_tbi(ctx.reg(0)));
                if (it == g_attrs.end() || !priority) { ctx.set_reg(0, EINVAL); return; }
                auto* attr = &it->second->host_attr;
                sched_param param{};
                if (set) param.sched_priority = *priority;
                int rc = set ? pthread_attr_setschedparam(attr, &param) : pthread_attr_getschedparam(attr, &param);
                if (!set && !rc) *priority = param.sched_priority;
                ctx.set_reg(0, rc);
            });
        }
        for (bool set : {false, true}) {
            add_func(set ? "pthread_attr_setschedpolicy" : "pthread_attr_getschedpolicy",
                     [set](GuestThreadContext& ctx) {
                std::lock_guard guard(g_pt_mu);
                auto it = g_attrs.find(strip_a64_tbi(ctx.reg(0)));
                if (it == g_attrs.end()) { ctx.set_reg(0, EINVAL); return; }
                auto* attr = &it->second->host_attr;
                auto* policy = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
                ctx.set_reg(0, set ? pthread_attr_setschedpolicy(attr, int(ctx.reg(1))) :
                        policy ? pthread_attr_getschedpolicy(attr, policy) : EINVAL);
            });
        }
        for (bool detach : {false,true}) {
            add_func(detach ? "pthread_attr_setdetachstate" : "pthread_attr_setstacksize",
                [detach](GuestThreadContext& ctx) {
                    std::lock_guard guard(g_pt_mu);
                    auto it = g_attrs.find(strip_a64_tbi(ctx.reg(0)));
                    if (it == g_attrs.end()) { ctx.set_reg(0,EINVAL); return; }
                    auto* attr = &it->second->host_attr;
                    ctx.set_reg(0, detach ? pthread_attr_setdetachstate(attr,ctx.reg(1))
                                          : pthread_attr_setstacksize(attr,ctx.reg(1)));
                });
        }
        streams::install<host_file, [](int code) { errno = code; },
                         [](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c) {
                             return GuestThreadContext::current().invoke_u64(pc, a, b, c);
                         }>([](const char* name, void* fn) { add_func(name, ndk_handler(name, fn)); });
        constexpr auto resolve_pc = +[](const void* pc, Dl_info* info) {
            return AArch64ElfLoader::instance().dladdr_guest(uintptr_t(pc), info);
        };
        constexpr auto capture = +[](GuestThreadContext& ctx, void** buffer, int count) {
            const uintptr_t base = uintptr_t(ctx.guest_stack_base());
            const trace::Stack stack{ctx.sp(), base + ctx.guest_stack_size(), ctx.reg(29), ctx.lr(), 4};
            return stack.sp < base ? 0 : trace::capture(buffer, count, stack, resolve_pc);
        };
        trace::install<resolve_pc>([](const char* name, void* fn) {
            add_func(name, ndk_handler(name, fn));
        });
        add_func("backtrace", [](GuestThreadContext& ctx) {
            auto** buffer = reinterpret_cast<void**>(strip_a64_tbi(ctx.reg(0)));
            ctx.set_reg(0, capture(ctx, buffer, int(ctx.reg(1))));
        });
        streams::install_formats([](const char* name, streams::FormatCall call) {
            add_func(name, [call](GuestThreadContext& ctx) {
                int result = call.run([&](unsigned i) { return ctx.reg(i); },
                                      [&](unsigned i) { return ctx.make_vararg_cursor(i, 0); },
                                      host_file);
                ctx.set_reg(0, uint64_t(int64_t(result)));
            });
        });
        add_c("pthread_kill", &Arm64Signals::send);
        auto wrap_sigsuspend = +[](const uint64_t* mask) {
            Arm64Signals::current().suspend(*mask);
            errno = EINTR;
            return -1;
        };
        add_c("sigsuspend", wrap_sigsuspend);
        add_c("sigsuspend64", wrap_sigsuspend);
        add_c("pthread_atfork", +[]() { return ENOSYS; });
        add_c("pause", +[]() {
            auto& signals = Arm64Signals::current();
            uint64_t mask = 0;
            signals.change_mask(0, nullptr, &mask);
            signals.suspend(mask);
            errno = EINTR;
            return -1;
        });
        add_func("ldiv", [](GuestThreadContext& ctx) {
            auto res = std::ldiv(static_cast<long>(ctx.reg(0)), static_cast<long>(ctx.reg(1)));
            ctx.set_reg(0, static_cast<uint64_t>(res.quot));
            ctx.set_reg(1, static_cast<uint64_t>(res.rem));
        });
        add_func("lldiv", [](GuestThreadContext& ctx) {
            auto res = std::lldiv(int64_t(ctx.reg(0)), int64_t(ctx.reg(1)));
            ctx.set_reg(0, res.quot);
            ctx.set_reg(1, res.rem);
        });
        add_func("imaxdiv", [](GuestThreadContext& ctx) {
            auto res = std::lldiv(int64_t(ctx.reg(0)), int64_t(ctx.reg(1)));
            ctx.set_reg(0, res.quot);
            ctx.set_reg(1, res.rem);
        });
        // Variadic FORTIFY / dprintf / BSD err/warn / GNU error formatting
        add_func("__sprintf_chk", [](GuestThreadContext& ctx) {
            char* dst = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0)));
            const size_t dst_len = static_cast<size_t>(ctx.reg(2));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(3)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(4, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            if (!dst || s.size() + 1 > dst_len) fortify_fail();
            std::memcpy(dst, s.data(), s.size() + 1);
            ctx.set_reg(0, static_cast<uint64_t>(s.size()));
        });
        add_func("dprintf", [](GuestThreadContext& ctx) {
            const int fd = static_cast<int>(ctx.reg(0));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(2, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            const ssize_t w = ::write(fd, s.data(), s.size());
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(w)));
        });
        add_func("vdprintf", [](GuestThreadContext& ctx) {
            const int fd = static_cast<int>(ctx.reg(0));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(2)));
            Aapcs64ArgCursor cur(va);
            std::string s = format_aapcs64_string(fmt, cur);
            const ssize_t w = ::write(fd, s.data(), s.size());
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(w)));
        });
        auto bsd_diag = [](GuestThreadContext& ctx, bool with_errno, bool do_exit, bool indirect) {
            const int saved_errno = errno;
            const int status = do_exit ? static_cast<int>(ctx.reg(0)) : 0;
            const size_t fmt_idx = do_exit ? 1 : 0;
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(fmt_idx)));
            std::string msg;
            if (fmt) {
                Aapcs64ArgCursor cur = indirect
                    ? Aapcs64ArgCursor(reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(fmt_idx + 1))))
                    : ctx.make_vararg_cursor(fmt_idx + 1, 0);
                msg = format_aapcs64_string(fmt, cur);
            }
            std::fprintf(stderr, "%s: %s", diagnostics::program_name(), msg.c_str());
            if (with_errno)
                std::fprintf(stderr, "%s%s", msg.empty() ? "" : ": ", diagnostics::error_text(saved_errno));
            std::fputc('\n', stderr);
            if (do_exit) std::exit(status);
        };
        add_func("err", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, true, true, false); });
        add_func("verr", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, true, true, true); });
        add_func("errx", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, false, true, false); });
        add_func("verrx", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, false, true, true); });
        add_func("warn", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, true, false, false); });
        add_func("vwarn", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, true, false, true); });
        add_func("warnx", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, false, false, false); });
        add_func("vwarnx", [bsd_diag](GuestThreadContext& c) { bsd_diag(c, false, false, true); });
        auto error_handler = [](GuestThreadContext& ctx, bool at_line) {
            const int status = int(ctx.reg(0));
            const char* file = at_line ? reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2))) : nullptr;
            const unsigned line = at_line ? unsigned(ctx.reg(3)) : 0;
            const size_t pos = at_line ? 4 : 2;
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(pos)));
            auto args = ctx.make_vararg_cursor(pos + 1, 0);
            bool emitted = diagnostics::report(int(ctx.reg(1)), file, line, [&](uintptr_t pc) {
                ctx.invoke_u64(strip_a64_tbi(pc));
                return true;
            }, [&] {
                if (fmt) std::fputs(format_aapcs64_string(fmt, args).c_str(), stderr);
            });
            if (emitted && status) std::exit(status);
        };
        add_func("error", [error_handler](GuestThreadContext& ctx) { error_handler(ctx, false); });
        add_func("error_at_line", [error_handler](GuestThreadContext& ctx) { error_handler(ctx, true); });
        add_func("__system_property_foreach", [](GuestThreadContext& ctx) {
            ctx.set_reg(0, 0);
        });
        auto mallinfo_handler = [](GuestThreadContext& ctx) {
            fill_bionic_mallinfo(reinterpret_cast<BionicMallinfo*>(strip_a64_tbi(ctx.reg(8))));
        };
        add_func("mallinfo", mallinfo_handler);
        add_func("mallinfo2", mallinfo_handler);
        add_func("__system_property_read_callback", [](GuestThreadContext& ctx) {
            const auto* pi = reinterpret_cast<const Arm64PropInfo*>(strip_a64_tbi(ctx.reg(0)));
            const uint64_t cb_pc = strip_a64_tbi(ctx.reg(1));
            const uint64_t cookie = ctx.reg(2);
            if (!pi || !cb_pc) return;
            char val[92]{};
            arm64_read_system_property_value(pi->name.c_str(), val, sizeof(val));
            ctx.invoke_u64(cb_pc, cookie, reinterpret_cast<uintptr_t>(pi->name.c_str()),
                           reinterpret_cast<uintptr_t>(val), 1);
        });
        // Guest code has no child process namespace. Do not exec or signal host processes.
        for (auto name : {"raise"})
            add_c(name, +[]() { errno = ENOSYS; return -1; });

        // ---- Runtime, lifecycle, TLS, auxv, identity ----
        add_func("__cxa_atexit", &a64_cxa_atexit_handler);
        add_func("__cxa_finalize", &a64_cxa_finalize_handler);
        add_func("__cxa_thread_atexit_impl", &a64_cxa_thread_atexit_impl_handler);
        add_c("__tls_get_addr", &bionic_tls_get_addr);
        add_c("__register_atfork", &wrap_register_atfork);
        add_c("__stack_chk_fail", &wrap_stack_chk_fail);
        add_c("__errno", &wrap_errno);
        add_c("perror", +[](const char* prefix) {
            const int saved = errno;
            std::perror(prefix);
            errno = saved;
        });
        add_c("__system_property_get", &wrap_sys_prop_get);
        add_c("android_get_device_api_level", &wrap_api_level);
        add_func("abort", [](GuestThreadContext& ctx) {
            void* frames[32];
            int n = capture(ctx, frames, 32);
            trace::report(frames, n, resolve_pc);
            std::abort();
        });
        add_c("__assert", &bionic_legacy_assert);
        add_c("__assert2", &bionic_assert2);
        add_c("exit", &std::exit);
        add_c("_exit", &::_exit);
        add_c("_Exit", &std::_Exit);
        add_c("getuid", &wrap_getuid);
        add_c("geteuid", &wrap_getuid);
        add_c("getgid", &wrap_getuid);
        add_c("getegid", &wrap_getuid);
        auto wrap_getresuid = +[](uid_t* r, uid_t* e, uid_t* s) -> int {
            const uid_t u = wrap_getuid();
            if (r) *r = u;
            if (e) *e = u;
            if (s) *s = u;
            return 0;
        };
        add_c("getresuid", wrap_getresuid);
        add_c("getresgid", wrap_getresuid);
        process::install<[](int error) { errno = error; }>(
            [](const char* name, auto fn) { add_c(name, fn); });
        add_c("getpid", &::getpid);
        add_c("gettid", &wrap_gettid);
        add_c("getpagesize", &wrap_getpagesize);

        // Synthetic AArch64 getauxval (never leak x86_64 host AT_HWCAP!)
        add_func("getauxval", [](GuestThreadContext& ctx) {
            uint64_t type = ctx.reg(0);
            uint64_t val = 0;
            switch (type) {
                case AT_HWCAP:
                    val = Arm64Engine::instance().synthetic_hwcap();
                    break;
                case AT_HWCAP2:
                    val = Arm64Engine::instance().synthetic_hwcap2();
                    break;
                case AT_PAGESZ:
                    val = static_cast<uint64_t>(pal::page_size());
                    break;
                case AT_CLKTCK:
                    val = static_cast<uint64_t>(::sysconf(_SC_CLK_TCK));
                    break;
                default:
                    errno = ENOENT;
                    val = 0;
                    break;
            }
            ctx.set_reg(0, val);
        });

        // AArch64 setjmp / longjmp / sigsetjmp / siglongjmp
        add_func("setjmp", [](GuestThreadContext& c) { a64_setjmp_common(c, true); });
        add_func("_setjmp", [](GuestThreadContext& c) { a64_setjmp_common(c, false); });
        add_func("sigsetjmp", [](GuestThreadContext& c) { a64_setjmp_common(c, c.reg(1) != 0); });
        add_func("longjmp", &a64_longjmp_common);
        add_func("_longjmp", &a64_longjmp_common);
        add_func("siglongjmp", &a64_longjmp_common);

        // ---- Allocators & memory ----
        add_c("malloc", &std::malloc);
        add_c("calloc", &std::calloc);
        add_c("realloc", &std::realloc);
        add_c("free", &std::free);
        add_c("posix_memalign", &::posix_memalign);
        add_c("memcpy", &std::memcpy);
        add_c("memmove", &std::memmove);
        add_c("memset", &std::memset);
        add_c("memcmp", &std::memcmp);
        add_c("memchr", static_cast<const void* (*)(const void*, int, size_t)>(&std::memchr));

        // ---- Strings, ctype, conversions ----
        add_c("strlen", &std::strlen);
        add_c("strnlen", &::strnlen);
        add_c("strcmp", &std::strcmp);
        add_c("strncmp", &std::strncmp);
        add_c("strcasecmp", &::strcasecmp);
        add_c("strncasecmp", &::strncasecmp);
        add_c("strcpy", &std::strcpy);
        add_c("strncpy", &std::strncpy);
        add_c("strlcpy", &wrap_strlcpy);
        add_c("strlcat", &wrap_strlcat);
        add_c("strcat", &std::strcat);
        add_c("strncat", &std::strncat);
        add_c("strchr", static_cast<const char* (*)(const char*, int)>(&std::strchr));
        add_c("strrchr", static_cast<const char* (*)(const char*, int)>(&std::strrchr));
        add_c("strstr", static_cast<const char* (*)(const char*, const char*)>(&std::strstr));
        add_c("strdup", &::strdup);
        add_c("strndup", &::strndup);
        add_c("atoi", &std::atoi);
        add_c("atol", &std::atol);
        add_c("atoll", &std::atoll);
        add_c("strtol", &std::strtol);
        add_c("strtoul", &std::strtoul);
        add_c("strtoll", &std::strtoll);
        add_c("strtoull", &std::strtoull);
        add_c("strtod", &std::strtod);
        add_c("strtof", &std::strtof);
        add_c("isdigit", &::isdigit);
        add_c("isxdigit", &::isxdigit);
        add_c("isalpha", &::isalpha);
        add_c("isalnum", &::isalnum);
        add_c("isspace", &::isspace);
        add_c("islower", &::islower);
        add_c("isupper", &::isupper);
        add_c("isprint", &::isprint);
        add_c("ispunct", &::ispunct);
        add_c("iscntrl", &::iscntrl);
        add_c("tolower", &::tolower);
        add_c("toupper", &::toupper);
        add_c("wcslen", &::wcslen);
        add_c("wmemcmp", &::wmemcmp);
        add_c("wmemcpy", &::wmemcpy);
        add_c("wmemmove", &::wmemmove);
        add_c("wmemset", &::wmemset);
        add_c("wmemchr", static_cast<wchar_t* (*)(const wchar_t*, wchar_t, size_t)>(&::wmemchr));

        // Fortify _chk
        add_c("__memcpy_chk", &wrap_memcpy_chk);
        add_c("__memmove_chk", &wrap_memmove_chk);
        add_c("__memset_chk", &wrap_memset_chk);
        add_c("__strlen_chk", &wrap_strlen_chk);
        add_c("__strcpy_chk", &wrap_strcpy_chk);
        add_c("__strcat_chk", &wrap_strcat_chk);
        add_c("__strchr_chk", &wrap_strchr_chk);
        add_c("__read_chk", &wrap_read_chk);
        add_c("__open_2", &wrap_open_2);
        add_c("strspn", &std::strspn);
        add_c("strcspn", &std::strcspn);
        add_c("rand", &std::rand);
        add_c("srand", &std::srand);
        add_c("mkstemp", &vfs::paths::temporary);
        add_c("fdopen", &wrap_fdopen);
        add_c("setbuf", &wrap_setbuf);

        // qsort / bsearch (wraps AArch64 guest comparator via HostClosurePool!)
        add_func("qsort", [](GuestThreadContext& ctx) {
            void* base = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0)));
            size_t nmemb = static_cast<size_t>(ctx.reg(1));
            size_t size = static_cast<size_t>(ctx.reg(2));
            uint64_t cmp_pc = strip_a64_tbi(ctx.reg(3));
            using CmpFn = int (*)(const void*, const void*);
            auto cmp = reinterpret_cast<CmpFn>(HostClosurePool::instance().get_or_create(
                cmp_pc, HostClosureKind::CFunction, "ILL"));
            if (cmp) std::qsort(base, nmemb, size, cmp);
        });
        add_func("bsearch", [](GuestThreadContext& ctx) {
            const void* key = reinterpret_cast<const void*>(strip_a64_tbi(ctx.reg(0)));
            const void* base = reinterpret_cast<const void*>(strip_a64_tbi(ctx.reg(1)));
            size_t nmemb = static_cast<size_t>(ctx.reg(2));
            size_t size = static_cast<size_t>(ctx.reg(3));
            uint64_t cmp_pc = strip_a64_tbi(ctx.reg(4));
            using CmpFn = int (*)(const void*, const void*);
            auto cmp = reinterpret_cast<CmpFn>(HostClosurePool::instance().get_or_create(
                cmp_pc, HostClosureKind::CFunction, "ILL"));
            void* found = cmp ? std::bsearch(key, base, nmemb, size, cmp) : nullptr;
            ctx.set_reg(0, reinterpret_cast<uint64_t>(found));
        });

        // ---- Variadic formatting & logging (AArch64-aware, NEVER forwards AArch64 va_list!) ----
        add_func("snprintf", [](GuestThreadContext& ctx) {
            char* buf = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0)));
            size_t cap = static_cast<size_t>(ctx.reg(1));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(3, 0);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(
                               format_aapcs64_printf(buf, cap, fmt, cur))));
        });
        add_func("vsnprintf", [](GuestThreadContext& ctx) {
            char* buf = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0)));
            size_t cap = static_cast<size_t>(ctx.reg(1));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(3)));
            Aapcs64ArgCursor cur(va);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(
                               format_aapcs64_printf(buf, cap, fmt, cur))));
        });
        add_func("__snprintf_chk", [](GuestThreadContext& ctx) {
            char* buf = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0)));
            size_t maxlen = static_cast<size_t>(ctx.reg(1));
            size_t slen = static_cast<size_t>(ctx.reg(3));
            if (maxlen > slen) wrap_stack_chk_fail();
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(4)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(5, 0);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(
                               format_aapcs64_printf(buf, maxlen, fmt, cur))));
        });
        add_func("__vsnprintf_chk", [](GuestThreadContext& ctx) {
            char* buf = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0)));
            size_t maxlen = static_cast<size_t>(ctx.reg(1));
            size_t slen = static_cast<size_t>(ctx.reg(3));
            if (maxlen > slen) wrap_stack_chk_fail();
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(4)));
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(5)));
            Aapcs64ArgCursor cur(va);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(
                               format_aapcs64_printf(buf, maxlen, fmt, cur))));
        });
        add_func("sprintf", [](GuestThreadContext& ctx) {
            char* buf = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(2, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            if (buf) std::memcpy(buf, s.c_str(), s.size() + 1);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(s.size())));
        });
        add_func("__vsprintf_chk", [](GuestThreadContext& ctx) {
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(4)));
            Aapcs64ArgCursor args(va);
            auto s = format_aapcs64_string(reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(3))), args);
            if (s.size() >= ctx.reg(2)) fortify_fail();
            std::memcpy(reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0))), s.c_str(), s.size()+1);
            ctx.set_reg(0, s.size());
        });
        add_func("vsprintf", [](GuestThreadContext& ctx) {
            char* buf = reinterpret_cast<char*>(strip_a64_tbi(ctx.reg(0)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(2)));
            Aapcs64ArgCursor cur(va);
            std::string s = format_aapcs64_string(fmt, cur);
            if (buf) std::memcpy(buf, s.c_str(), s.size() + 1);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(s.size())));
        });
        add_func("printf", [](GuestThreadContext& ctx) {
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(1, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            std::fwrite(s.data(), 1, s.size(), stdout);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(s.size())));
        });
        add_func("fprintf", [](GuestThreadContext& ctx) {
            FILE* f = host_file(reinterpret_cast<FILE*>(strip_a64_tbi(ctx.reg(0))));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(2, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            std::fwrite(s.data(), 1, s.size(), f);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(s.size())));
        });
        for (bool file : {false, true}) {
            add_func(file ? "vfprintf" : "vprintf", [file](GuestThreadContext& ctx) {
                FILE* f = file ? host_file(reinterpret_cast<FILE*>(strip_a64_tbi(ctx.reg(0)))) : stdout;
                const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(file)));
                auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(file + 1)));
                Aapcs64ArgCursor cur(va);
                std::string s = format_aapcs64_string(fmt, cur);
                ctx.set_reg(0, std::fwrite(s.data(), 1, s.size(), f) == s.size() ? s.size() : -1);
            });
        }
        add_func("asprintf", [](GuestThreadContext& ctx) {
            auto** out = reinterpret_cast<char**>(strip_a64_tbi(ctx.reg(0)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(2, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            char* buf = static_cast<char*>(std::malloc(s.size() + 1));
            if (!buf) {
                ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(-1)));
                return;
            }
            std::memcpy(buf, s.c_str(), s.size() + 1);
            if (out) *out = buf;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(s.size())));
        });
        add_func("vasprintf", [](GuestThreadContext& ctx) {
            auto** out = reinterpret_cast<char**>(strip_a64_tbi(ctx.reg(0)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(2)));
            Aapcs64ArgCursor cur(va);
            std::string s = format_aapcs64_string(fmt, cur);
            char* buf = static_cast<char*>(std::malloc(s.size() + 1));
            if (!buf) {
                ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(-1)));
                return;
            }
            std::memcpy(buf, s.c_str(), s.size() + 1);
            if (out) *out = buf;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(s.size())));
        });

        // ---- liblog.so (non-variadic symbols registered in register_ndk() via arm64_log.hpp) ----
        add_func("__android_log_print", [](GuestThreadContext& ctx) {
            int prio = static_cast<int>(ctx.reg(0));
            const char* tag = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(3, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(
                               arm64_log_emit_stderr(0, prio, tag, s.c_str()))));
        });
        add_func("__android_log_buf_print", [](GuestThreadContext& ctx) {
            int buf_id = static_cast<int>(ctx.reg(0));
            int prio = static_cast<int>(ctx.reg(1));
            const char* tag = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(3)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(4, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(
                               arm64_log_emit_stderr(buf_id, prio, tag, s.c_str()))));
        });
        add_func("__android_log_vprint", [](GuestThreadContext& ctx) {
            int prio = static_cast<int>(ctx.reg(0));
            const char* tag = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(3)));
            Aapcs64ArgCursor cur(va);
            std::string s = format_aapcs64_string(fmt, cur);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(
                               arm64_log_emit_stderr(0, prio, tag, s.c_str()))));
        });
        add_func("__android_log_assert", [](GuestThreadContext& ctx) {
            const char* cond = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            const char* tag = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(3, 0);
            std::string s = fmt ? format_aapcs64_string(fmt, cur) : "";
            std::fprintf(stderr, "[Artlet][ARM64Assert][%s] %s: %s\n",
                         tag ? tag : "", cond ? cond : "", s.c_str());
            std::abort();
        });

        // ---- Data Objects (SymbolKind::Object -> REAL addresses, never SVC stubs!) ----
        add_obj("_ctype_", &bionic_ctype);
        add_obj("__sF", bionic_sF_table());
        add_obj("stdin", bionic_stdin_ptr());
        add_obj("stdout", bionic_stdout_ptr());
        add_obj("stderr", bionic_stderr_ptr());
        add_obj("environ", &environ);

        // ---- stdio ----
        add_c("fopen", &wrap_fopen);
        add_c("fopen64", &wrap_fopen);
        add_c("freopen", &wrap_freopen);
        add_c("freopen64", &wrap_freopen);
        add_c("fmemopen", &wrap_fmemopen);
        add_c("open_memstream", &wrap_open_memstream);
        add_c("open_wmemstream", &wrap_open_wmemstream);
        auto wrap_funopen = +[](uintptr_t cookie, uintptr_t rd, uintptr_t wr, uintptr_t sk,
                                uintptr_t cl) -> FILE* {
            const char* mode = (rd && wr) ? "r+" : (wr ? "w" : "r");
            return wrap_guest_file(
                streams::open_callbacks(
                    [](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c) {
                        return GuestThreadContext::current().invoke_u64(pc, a, b, c);
                    },
                    cookie, rd, wr, sk, cl),
                mode);
        };
        add_c("funopen", wrap_funopen);
        add_c("funopen64", wrap_funopen);
        add_c("fclose", &wrap_fclose);
        add_c("fread", &wrap_fread);
        add_c("fwrite", &wrap_fwrite);
        add_c("__fread_chk", +[](void* p, size_t s, size_t n, FILE* f, size_t bos) {
            return checked_fread(p, s, n, host_file(f), bos);
        });
        add_c("__fwrite_chk", +[](const void* p, size_t s, size_t n, FILE* f, size_t bos) {
            return checked_fwrite(p, s, n, host_file(f), bos);
        });
        add_c("fputc", &wrap_fputc);
        add_c("putc", &wrap_fputc);
        add_c("fputs", &wrap_fputs);
        add_c("fseek", &wrap_fseek);
        add_c("ftell", &wrap_ftell);
        add_c("getc", &wrap_getc);
        add_c("ungetc", &wrap_ungetc);
        add_c("fseeko", &wrap_fseeko);
        add_c("ftello", &wrap_ftello);
        add_c("puts", &std::puts);
        add_c("remove", &vfs::paths::remove);
        add_c("android_set_abort_message", &wrap_set_abort_msg);
        add_c("__ctype_get_mb_cur_max", &wrap_mb_cur_max);

        // openat / ioctl / syslog (AArch64 variadic-safe)
        auto openat_handler = [](GuestThreadContext& ctx) {
            int dirfd = static_cast<int>(ctx.reg(0));
            const char* path = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            int host_flags = aarch64_open_flags_to_host(static_cast<int>(ctx.reg(2)));
            mode_t mode = (host_flags & (O_CREAT | O_TMPFILE)) ? static_cast<mode_t>(ctx.reg(3)) : 0;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(procfs::open_at(dirfd, path, host_flags, mode))));
        };
        add_func("openat", openat_handler);
        add_func("openat64", openat_handler);
        add_c("__openat_2", &wrap_openat_2);
        add_c("faccessat", &vfs::faccessat);
        add_c("mkdirat", &vfs::paths::mkdirat);
        add_c("readlinkat", &vfs::readlinkat);
        add_c("renameat", &vfs::paths::renameat);
        add_c("renameat2", +[](int olddirfd, const char* oldpath, int newdirfd, const char* newpath, unsigned) -> int {
            return vfs::paths::renameat(olddirfd, oldpath, newdirfd, newpath);
        });
        add_func("ioctl", [](GuestThreadContext& ctx) {
            int fd = static_cast<int>(ctx.reg(0));
            unsigned long req = static_cast<unsigned long>(ctx.reg(1));
            unsigned long arg = static_cast<unsigned long>(ctx.reg(2));
            int result = session::control_request(unsigned(req))
                ? session::control(fd, unsigned(req), reinterpret_cast<void*>(strip_a64_tbi(arg)))
                : ::ioctl(session::descriptor(fd), req, arg);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(result)));
        });
        add_func("syslog", [](GuestThreadContext& ctx) {
            int prio = static_cast<int>(ctx.reg(0));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            Aapcs64ArgCursor cur = ctx.make_vararg_cursor(2, 0);
            std::string s = format_aapcs64_string(fmt, cur);
            std::fprintf(stderr, "[Artlet][ARM64Syslog][%d] %s\n", prio, s.c_str());
        });
        add_func("vsyslog", [](GuestThreadContext& ctx) {
            int prio = static_cast<int>(ctx.reg(0));
            const char* fmt = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            auto* va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(2)));
            Aapcs64ArgCursor cur(va);
            std::string s = format_aapcs64_string(fmt, cur);
            std::fprintf(stderr, "[Artlet][ARM64Syslog][%d] %s\n", prio, s.c_str());
        });

        // AArch64 IEEE binary128 long double conversions (return 128-bit in v0!)
        add_func("strtold", [](GuestThreadContext& ctx) {
            const char* nptr = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            char** endptr = reinterpret_cast<char**>(strip_a64_tbi(ctx.reg(1)));
            __float128 r = ::strtof128(nptr, endptr);
            A64Vector v{};
            std::memcpy(&v, &r, sizeof(v));
            ctx.set_vec(0, v);
        });
        add_func("strtold_l", [](GuestThreadContext& ctx) {
            const char* nptr = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            char** endptr = reinterpret_cast<char**>(strip_a64_tbi(ctx.reg(1)));
            locale_t loc = reinterpret_cast<locale_t>(strip_a64_tbi(ctx.reg(2)));
            __float128 r = ::strtof128_l(nptr, endptr, loc);
            A64Vector v{};
            std::memcpy(&v, &r, sizeof(v));
            ctx.set_vec(0, v);
        });
        auto wide_number = [](GuestThreadContext& ctx, bool localized) {
            auto* text = reinterpret_cast<const wchar_t*>(strip_a64_tbi(ctx.reg(0)));
            auto** end = reinterpret_cast<wchar_t**>(strip_a64_tbi(ctx.reg(1)));
            auto loc = localized ? reinterpret_cast<locale_t>(strip_a64_tbi(ctx.reg(2))) : nullptr;
            __float128 result = loc && loc != LC_GLOBAL_LOCALE ? ::wcstof128_l(text, end, loc)
                                                               : ::wcstof128(text, end);
            ctx.set_vec(0, std::bit_cast<A64Vector>(result));
        };
        add_func("wcstold", [wide_number](GuestThreadContext& ctx) { wide_number(ctx, false); });
        add_func("wcstold_l", [wide_number](GuestThreadContext& ctx) { wide_number(ctx, true); });

        // Locale, wchar, multibyte, directory & filesystem symbols required by NDK libc++_shared.so
        // (*_l character/string/numeric/time functions are registered via shared arm64_libc.hpp)
        add_c("setlocale", &wrap_setlocale);
        add_c("newlocale", &wrap_newlocale);
        add_c("freelocale", &wrap_freelocale);
        add_c("uselocale", &::uselocale);
        add_c("localeconv", &::localeconv);
        add_c("btowc", &::btowc);
        add_c("wctob", &::wctob);
        add_c("mbrlen", &::mbrlen);
        add_c("mbrtowc", &::mbrtowc);
        add_c("mbsrtowcs", &::mbsrtowcs);
        add_c("mbsnrtowcs", &::mbsnrtowcs);
        add_c("mbtowc", &::mbtowc);
        add_c("wcrtomb", &::wcrtomb);
        add_c("wcsnrtombs", &::wcsnrtombs);
        add_c("wcsrtombs", &arm64_wcsrtombs);
        add_c("wcstod", &::wcstod);
        add_c("wcstof", &::wcstof);
        add_c("wcstol", &::wcstol);
        add_c("wcstoll", &::wcstoll);
        add_c("wcstoul", &::wcstoul);
        add_c("wcstoull", &::wcstoull);

        add_c("chdir", &vfs::paths::chdir);
        add_c("opendir", &vfs::open_dir);
        add_c("fdopendir", &::fdopendir);
        add_c("dirfd", &::dirfd);
        add_c("readdir", &::readdir);
        add_c("readdir64", &::readdir);
        auto wrap_readdir_r = +[](DIR* dirp, struct dirent* entry, struct dirent** result) -> int {
            if (!dirp || !entry || !result) return EINVAL;
            errno = 0;
            struct dirent* d = ::readdir(dirp);
            if (!d) {
                *result = nullptr;
                return errno;
            }
            std::memcpy(entry, d, sizeof(struct dirent));
            *result = entry;
            return 0;
        };
        add_c("readdir_r", wrap_readdir_r);
        add_c("readdir64_r", wrap_readdir_r);
        add_c("rewinddir", &::rewinddir);
        add_c("eventfd", &::eventfd);
        add_c("eventfd_read", &::eventfd_read);
        add_c("eventfd_write", &::eventfd_write);
        add_c("timerfd_create", &::timerfd_create);
        add_c("timerfd_settime", &::timerfd_settime);
        add_c("timerfd_gettime", &::timerfd_gettime);
        add_c("epoll_create", &::epoll_create);
        add_c("epoll_create1", &::epoll_create1);
        add_c("epoll_ctl", &aarch64_epoll_ctl);
        add_c("epoll_wait", +[](int epfd, AArch64EpollEvent* events, int maxevents, int timeout) {
            return aarch64_epoll_wait(epfd, events, maxevents, timeout, nullptr);
        });
        add_c("epoll_pwait", +[](int epfd, AArch64EpollEvent* events, int maxevents, int timeout,
                                 const uint64_t* sigmask) {
            return aarch64_epoll_wait(epfd, events, maxevents, timeout, sigmask);
        });
        add_c("epoll_pwait64", +[](int epfd, AArch64EpollEvent* events, int maxevents, int timeout,
                                   const uint64_t* sigmask) {
            return aarch64_epoll_wait(epfd, events, maxevents, timeout, sigmask);
        });
        auto wrap_epoll_pwait2 = +[](int epfd, AArch64EpollEvent* events, int maxevents,
                                     const struct timespec* tmo, const uint64_t* sigmask) -> int {
            int timeout_ms = -1;
            if (tmo) {
                const int64_t ms = static_cast<int64_t>(tmo->tv_sec) * 1000 +
                                   (tmo->tv_nsec + 999999) / 1000000;
                timeout_ms = ms > INT32_MAX ? INT32_MAX : (ms < 0 ? 0 : static_cast<int>(ms));
            }
            return aarch64_epoll_wait(epfd, events, maxevents, timeout_ms, sigmask);
        };
        add_c("epoll_pwait2", wrap_epoll_pwait2);
        add_c("epoll_pwait2_64", wrap_epoll_pwait2);
        add_c("arc4random", &bionic_arc4random);
        add_c("arc4random_buf", &bionic_arc4random_buf);
        add_c("arc4random_uniform", &bionic_arc4random_uniform);
        // Route guest popen/pclose/system into Artlet's sandboxed VirtualShellHost (never host shell).
        add_c("popen", &wrap_popen);
        add_c("pclose", &wrap_pclose);
        add_c("system", &artlet::guest::invoke_guest_system);
        add_c("fallocate64", &::fallocate);
        add_c("alphasort", &::alphasort);
        add_c("alphasort64", &::alphasort);
        add_c("versionsort", &::versionsort);
        add_c("versionsort64", &::versionsort);
        add_c("closedir", &::closedir);
        add_c("fchdir", &vfs::paths::fchdir);
        add_c("fchown", &::fchown);
        add_c("chown", +[](const char* path, uid_t owner, gid_t group) -> int {
            auto resolved = vfs::paths::resolve(AT_FDCWD, path, vfs::paths::Intent::Mutate);
            return resolved.empty() ? -1 : ::chown(resolved.c_str(), owner, group);
        });
        add_c("lchown", +[](const char* path, uid_t owner, gid_t group) -> int {
            auto resolved = vfs::paths::resolve(AT_FDCWD, path, vfs::paths::Intent::Mutate);
            return resolved.empty() ? -1 : ::lchown(resolved.c_str(), owner, group);
        });
        add_c("fchownat", +[](int dirfd, const char* path, uid_t owner, gid_t group, int flags) -> int {
            auto resolved = vfs::paths::resolve(dirfd, path, vfs::paths::Intent::Mutate);
            if (resolved.empty()) return -1;
            return ::fchownat(AT_FDCWD, resolved.c_str(), owner, group, flags);
        });
        add_c("fchmod", &::fchmod);
        add_c("fchmodat", &vfs::paths::fchmodat);
        add_c("isatty", +[](int fd) { return ::isatty(session::descriptor(fd)); });
        add_c("link", &vfs::paths::link);
        add_c("linkat", &vfs::paths::linkat);
        add_c("symlink", &vfs::paths::symlink);
        add_c("symlinkat", &vfs::paths::symlinkat);
        add_c("readlink", &vfs::readlink);
        add_c("unlinkat", &vfs::paths::unlinkat);
        add_c("truncate", &vfs::paths::truncate);
        add_c("truncate64", &vfs::paths::truncate);
        add_c("utimensat", &::utimensat);
        add_c("futimens", &::futimens);
        add_c("futimes", &::futimes);
        add_c("lutimes", +[](const char* path, const struct timeval tv[2]) -> int {
            auto resolved = vfs::paths::resolve(AT_FDCWD, path, vfs::paths::Intent::Mutate);
            return resolved.empty() ? -1 : ::lutimes(resolved.c_str(), tv);
        });
        add_c("futimesat", +[](int dirfd, const char* path, const struct timeval tv[2]) -> int {
            if (!path) return ::futimes(dirfd, tv);
            auto resolved = vfs::paths::resolve(dirfd, path, vfs::paths::Intent::Mutate);
            return resolved.empty() ? -1 : ::utimes(resolved.c_str(), tv);
        });
        add_c("memfd_create", &::memfd_create);
        add_c("getitimer", &::getitimer);
        add_c("setitimer", &::setitimer);
        add_c("clock_getcpuclockid", &::clock_getcpuclockid);
        add_c("getifaddrs", &::getifaddrs);
        add_c("freeifaddrs", &::freeifaddrs);
        add_c("sendfile", &::sendfile);
        add_c("sendfile64", &::sendfile);
        add_c("statvfs", &vfs::paths::vfs_stat);
        add_c("statvfs64", &vfs::paths::vfs_stat);
        add_c("fstatvfs", &::fstatvfs);
        add_c("fstatvfs64", &::fstatvfs);
        add_c("pathconf", &wrap_pathconf);
        add_c("fpathconf", +[](int fd, int name) -> long {
            switch (name) {
                case 1: return ::fpathconf(fd, _PC_LINK_MAX);
                case 2: return ::fpathconf(fd, _PC_MAX_CANON);
                case 3: return ::fpathconf(fd, _PC_MAX_INPUT);
                case 4: return ::fpathconf(fd, _PC_NAME_MAX);
                case 5: return ::fpathconf(fd, _PC_PATH_MAX);
                case 6: return ::fpathconf(fd, _PC_PIPE_BUF);
                default: return ::fpathconf(fd, name);
            }
        });
        add_c("__read_chk", +[](int fd, void* buf, size_t count, size_t bos) -> ssize_t {
            if (count > bos) fortify_fail();
            return session::read(fd, buf, count);
        });
        add_c("__write_chk", +[](int fd, const void* buf, size_t count, size_t bos) -> ssize_t {
            if (count > bos) fortify_fail();
            return session::write(fd, buf, count);
        });
        auto wrap_pread_chk = +[](int fd, void* buf, size_t count, off_t off, size_t bos) -> ssize_t {
            if (count > bos) fortify_fail();
            return ::pread(fd, buf, count, off);
        };
        auto wrap_pwrite_chk = +[](int fd, const void* buf, size_t count, off_t off, size_t bos) -> ssize_t {
            if (count > bos) fortify_fail();
            return resource_limits::pwrite(fd, buf, count, off);
        };
        add_c("__pread_chk", wrap_pread_chk);
        add_c("__pread64_chk", wrap_pread_chk);
        add_c("__pwrite_chk", wrap_pwrite_chk);
        add_c("__pwrite64_chk", wrap_pwrite_chk);
        add_c("__getcwd_chk", +[](char* buf, size_t len, size_t buflen) -> char* {
            if (len > buflen) fortify_fail();
            return vfs::paths::getcwd(buf, len);
        });
        add_c("__readlink_chk", +[](const char* path, char* buf, size_t len, size_t buflen) -> ssize_t {
            if (len > buflen) fortify_fail();
            return vfs::readlink(path, buf, len);
        });
        add_c("__readlinkat_chk", +[](int dirfd, const char* path, char* buf, size_t len, size_t buflen) -> ssize_t {
            if (len > buflen) fortify_fail();
            return vfs::readlinkat(dirfd, path, buf, len);
        });
        add_c("__poll_chk", +[](struct pollfd* fds, nfds_t nfds, int timeout, size_t fds_size) -> int {
            if (nfds > fds_size / sizeof(struct pollfd)) fortify_fail();
            return session::poll(fds, nfds, timeout);
        });
        add_c("__recvfrom_chk", +[](int fd, void* buf, size_t len, size_t buflen, int flags,
                                    struct sockaddr* src, socklen_t* addrlen) -> ssize_t {
            if (len > buflen) fortify_fail();
            return ::recvfrom(fd, buf, len, flags, src, addrlen);
        });
        add_c("__sendto_chk", +[](int fd, const void* buf, size_t len, size_t buflen, int flags,
                                  const struct sockaddr* dst, socklen_t addrlen) -> ssize_t {
            if (len > buflen) fortify_fail();
            return ::sendto(fd, buf, len, flags, dst, addrlen);
        });
        auto wrap_creat = +[](const char* path, mode_t mode) -> int {
            return procfs::open_at(AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode);
        };
        add_c("creat", wrap_creat);
        add_c("creat64", wrap_creat);
        add_c("posix_fallocate", &::posix_fallocate);
        add_c("posix_fallocate64", &::posix_fallocate);
        add_c("fallocate", &::fallocate);
        add_c("fallocate64", &::fallocate);
        auto wrap_ppoll = +[](struct pollfd* fds, nfds_t nfds, const struct timespec* tmo,
                              const uint64_t* bmask) -> int {
            sigset_t hmask{};
            sigset_t* pmask = nullptr;
            if (bmask) {
                sigemptyset(&hmask);
                for (int s = 1; s <= 64; ++s) {
                    if ((*bmask >> (s - 1)) & 1ull) sigaddset(&hmask, s);
                }
                pmask = &hmask;
            }
            return ::ppoll(fds, nfds, tmo, pmask);
        };
        add_c("ppoll", wrap_ppoll);
        add_c("ppoll64", wrap_ppoll);
        auto wrap_ppoll_chk = +[](struct pollfd* fds, nfds_t nfds, const struct timespec* tmo,
                                  const uint64_t* bmask, size_t fds_size) -> int {
            if (nfds > fds_size / sizeof(struct pollfd)) fortify_fail();
            sigset_t hmask{};
            sigset_t* pmask = nullptr;
            if (bmask) {
                sigemptyset(&hmask);
                for (int s = 1; s <= 64; ++s) {
                    if ((*bmask >> (s - 1)) & 1ull) sigaddset(&hmask, s);
                }
                pmask = &hmask;
            }
            return ::ppoll(fds, nfds, tmo, pmask);
        };
        add_c("__ppoll_chk", wrap_ppoll_chk);
        add_c("__ppoll64_chk", wrap_ppoll_chk);

        // ---- POSIX files, stat (AArch64 128B struct), mmap/mprotect/munmap, time ----
        add_func("open", [](GuestThreadContext& ctx) {
            const char* path = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            int host_flags = aarch64_open_flags_to_host(static_cast<int>(ctx.reg(1)));
            mode_t mode = (host_flags & (O_CREAT | O_TMPFILE)) ? static_cast<mode_t>(ctx.reg(2)) : 0;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(procfs::open_at(AT_FDCWD, path, host_flags, mode))));
        });
        add_func("open64", [](GuestThreadContext& ctx) {
            const char* path = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            int host_flags = aarch64_open_flags_to_host(static_cast<int>(ctx.reg(1)));
            mode_t mode = (host_flags & (O_CREAT | O_TMPFILE)) ? static_cast<mode_t>(ctx.reg(2)) : 0;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(procfs::open_at(AT_FDCWD, path, host_flags, mode))));
        });
        add_func("fcntl", [](GuestThreadContext& ctx) {
            int fd = static_cast<int>(ctx.reg(0));
            int cmd = static_cast<int>(ctx.reg(1));
            long arg = static_cast<long>(ctx.reg(2));
            if (cmd == F_SETFL) {
                arg = aarch64_open_flags_to_host(static_cast<int>(arg));
            }
            int rc = resource_limits::control(fd, cmd, arg);
            if (cmd == F_GETFL && rc >= 0) {
                rc = host_open_flags_to_aarch64(rc);
            }
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        auto stat_handler = [](GuestThreadContext& ctx) {
            const char* path = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            auto* dst = reinterpret_cast<AArch64Stat*>(strip_a64_tbi(ctx.reg(1)));
            struct stat hst{};
            int rc = vfs::stat_at(AT_FDCWD, path, &hst, 0);
            if (rc == 0) host_stat_to_aarch64(hst, dst);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        };
        auto fstat_handler = [](GuestThreadContext& ctx) {
            int fd = static_cast<int>(ctx.reg(0));
            auto* dst = reinterpret_cast<AArch64Stat*>(strip_a64_tbi(ctx.reg(1)));
            struct stat hst{};
            int rc = vfs::stat_fd(fd, &hst);
            if (rc == 0) host_stat_to_aarch64(hst, dst);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        };
        auto lstat_handler = [](GuestThreadContext& ctx) {
            const char* path = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            auto* dst = reinterpret_cast<AArch64Stat*>(strip_a64_tbi(ctx.reg(1)));
            struct stat hst{};
            int rc = vfs::stat_at(AT_FDCWD, path, &hst, AT_SYMLINK_NOFOLLOW);
            if (rc == 0) host_stat_to_aarch64(hst, dst);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        };
        auto fstatat_handler = [](GuestThreadContext& ctx) {
            int dirfd = static_cast<int>(ctx.reg(0));
            const char* path = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            auto* dst = reinterpret_cast<AArch64Stat*>(strip_a64_tbi(ctx.reg(2)));
            int flags = static_cast<int>(ctx.reg(3));
            struct stat hst{};
            int rc = vfs::stat_at(dirfd, path, &hst, flags);
            if (rc == 0) host_stat_to_aarch64(hst, dst);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        };
        add_func("stat", stat_handler);
        add_func("stat64", stat_handler);
        add_func("fstat", fstat_handler);
        add_func("fstat64", fstat_handler);
        add_func("lstat", lstat_handler);
        add_func("lstat64", lstat_handler);
        add_func("fstatat", fstatat_handler);
        add_func("fstatat64", fstatat_handler);

        // mmap/munmap/mprotect/mremap routed centrally for Host-NX + synchronized JIT invalidation
        auto mmap_handler = [](GuestThreadContext& ctx) {
            void* p = Arm64Engine::instance().guest_mmap(
                reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0))),
                static_cast<size_t>(ctx.reg(1)), static_cast<int>(ctx.reg(2)),
                static_cast<int>(ctx.reg(3)), static_cast<int>(ctx.reg(4)),
                static_cast<off_t>(ctx.reg(5)));
            ctx.set_reg(0, reinterpret_cast<uint64_t>(p));
        };
        add_func("mmap", mmap_handler);
        add_func("mmap64", mmap_handler);
        add_func("munmap", [](GuestThreadContext& ctx) {
            int rc = Arm64Engine::instance().guest_munmap(
                reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0))),
                static_cast<size_t>(ctx.reg(1)));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("mprotect", [](GuestThreadContext& ctx) {
            int rc = Arm64Engine::instance().guest_mprotect(
                reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0))),
                static_cast<size_t>(ctx.reg(1)), static_cast<int>(ctx.reg(2)));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("mremap", [](GuestThreadContext& ctx) {
            void* p = Arm64Engine::instance().guest_mremap(
                reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0))),
                static_cast<size_t>(ctx.reg(1)), static_cast<size_t>(ctx.reg(2)),
                static_cast<int>(ctx.reg(3)),
                reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(4))));
            ctx.set_reg(0, reinterpret_cast<uint64_t>(p));
        });
        auto sigprocmask_handler = [](GuestThreadContext& ctx) {
            int how = static_cast<int>(ctx.reg(0));
            const auto* in_mask = reinterpret_cast<const uint64_t*>(strip_a64_tbi(ctx.reg(1)));
            auto* out_mask = reinterpret_cast<uint64_t*>(strip_a64_tbi(ctx.reg(2)));
            int rc = aarch64_apply_sigprocmask(how, in_mask, out_mask);
            if (rc != 0) {
                errno = rc;
                ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(-1)));
            } else {
                ctx.set_reg(0, 0);
            }
        };
        add_func("sigprocmask", sigprocmask_handler);
        add_func("sigprocmask64", sigprocmask_handler);
        auto pthread_sigmask_handler = [](GuestThreadContext& ctx) {
            int how = static_cast<int>(ctx.reg(0));
            const auto* in_mask = reinterpret_cast<const uint64_t*>(strip_a64_tbi(ctx.reg(1)));
            auto* out_mask = reinterpret_cast<uint64_t*>(strip_a64_tbi(ctx.reg(2)));
            int rc = aarch64_apply_sigprocmask(how, in_mask, out_mask);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        };
        add_func("pthread_sigmask", pthread_sigmask_handler);
        add_func("pthread_sigmask64", pthread_sigmask_handler);

        // Raw syscall() C wrapper: x0 is AArch64 syscall number, x1..x6 are args!
        add_func("syscall", [](GuestThreadContext& ctx) {
            uint64_t nr = ctx.reg(0);
            uint64_t a[6] = {ctx.reg(1), ctx.reg(2), ctx.reg(3), ctx.reg(4), ctx.reg(5), ctx.reg(6)};
            ctx.set_reg(8, nr);
            for (size_t i = 0; i < 6; ++i) ctx.set_reg(i, a[i]);
            handle_aarch64_raw_syscall(ctx);
            int64_t res = static_cast<int64_t>(ctx.reg(0));
            if (res < 0 && res > -4096) {
                errno = static_cast<int>(-res);
                ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(-1)));
            }
        });

        add_c("madvise", &::madvise);
        add_c("msync", &::msync);
        add_c("mincore", &::mincore);
        add_c("close", &session::close_fd);
        add_c("read", &session::read);
        add_c("write", &session::write);
        add_c("pread", &::pread);
        add_c("pread64", &::pread);
        add_c("pwrite", &resource_limits::pwrite);
        add_c("pwrite64", &resource_limits::pwrite);
        add_c("lseek", &::lseek);
        add_c("lseek64", &::lseek);
        add_c("ftruncate", &resource_limits::truncate_fd);
        add_c("ftruncate64", &resource_limits::truncate_fd);
        add_c("fsync", &::fsync);
        add_c("fdatasync", &::fdatasync);
        add_c("flock", &::flock);
        add_c("dup", &resource_limits::duplicate);
        add_c("dup2", &resource_limits::duplicate_to);
        add_c("pipe", &resource_limits::make_pipe);
        add_c("pipe2", &resource_limits::make_pipe2);
        add_c("unlink", &vfs::paths::unlink);
        add_c("rename", &vfs::paths::rename);
        add_c("mkdir", &vfs::paths::mkdir);
        add_c("rmdir", &vfs::paths::rmdir);
        add_c("access", &vfs::access);
        add_c("getcwd", &vfs::paths::getcwd);
        add_c("realpath", &vfs::paths::realpath);
        add_c("clock_gettime", &::clock_gettime);
        add_c("gettimeofday", &::gettimeofday);
        add_c("time", &::time);
        add_c("nanosleep", &::nanosleep);
        add_c("usleep", &::usleep);
        add_c("sleep", &::sleep);
        add_c("getenv", &std::getenv);

        // ---- pthread (AArch64 translated thread entrypoints, once, keys, sync primitives) ----
        add_func("pthread_create", [](GuestThreadContext& ctx) {
            auto* out_tid = reinterpret_cast<pthread_t*>(strip_a64_tbi(ctx.reg(0)));
            uintptr_t attr_addr = strip_a64_tbi(ctx.reg(1));
            uint64_t start_pc = strip_a64_tbi(ctx.reg(2));
            uint64_t arg = ctx.reg(3);
            const pthread_attr_t* host_attr = nullptr;
            if (attr_addr != 0) {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_attrs.find(attr_addr); it != g_attrs.end()) {
                    host_attr = &it->second->host_attr;
                }
            }
            auto* payload = new A64PthreadStartPayload{start_pc, arg, dl::retain(start_pc)};
            int rc = ::pthread_create(out_tid, host_attr, &a64_pthread_trampoline, payload);
            if (rc != 0) delete payload;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_c("pthread_join", &::pthread_join);
        add_c("pthread_detach", &::pthread_detach);
        add_c("pthread_self", &::pthread_self);
        add_c("pthread_getcpuclockid", &::pthread_getcpuclockid);
        add_c("pthread_equal", &::pthread_equal);
        add_func("pthread_once", &a64_pthread_once_handler);
        add_c("pthread_gettid_np", &guest_thread_id);
        add_func("pthread_mutexattr_init", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* ha = new pthread_mutexattr_t;
            int rc = ::pthread_mutexattr_init(ha);
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                g_mutexattrs[a] = ha;
            }
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutexattr_destroy", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            pthread_mutexattr_t* ha = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_mutexattrs.find(a); it != g_mutexattrs.end()) {
                    ha = it->second;
                    g_mutexattrs.erase(it);
                }
            }
            int rc = ha ? ::pthread_mutexattr_destroy(ha) : 0;
            delete ha;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutexattr_settype", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            int type = static_cast<int>(ctx.reg(1));
            int host_type = PTHREAD_MUTEX_NORMAL;
            if (type == 1) host_type = PTHREAD_MUTEX_RECURSIVE;
            else if (type == 2) host_type = PTHREAD_MUTEX_ERRORCHECK;
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_mutexattrs.find(a);
            int rc = it != g_mutexattrs.end() ? ::pthread_mutexattr_settype(it->second, host_type) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutexattr_gettype", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
            if (!out) { ctx.set_reg(0, EINVAL); return; }
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_mutexattrs.find(a);
            if (it == g_mutexattrs.end()) { ctx.set_reg(0, EINVAL); return; }
            int host_type = PTHREAD_MUTEX_NORMAL;
            int rc = ::pthread_mutexattr_gettype(it->second, &host_type);
            if (rc == 0) {
                *out = host_type == PTHREAD_MUTEX_RECURSIVE ? 1
                     : (host_type == PTHREAD_MUTEX_ERRORCHECK ? 2 : 0);
            }
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutexattr_getpshared", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_mutexattrs.find(a);
            int rc = (it != g_mutexattrs.end() && out) ? ::pthread_mutexattr_getpshared(it->second, out) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutexattr_setpshared", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_mutexattrs.find(a);
            int rc = it != g_mutexattrs.end()
                ? ::pthread_mutexattr_setpshared(it->second, static_cast<int>(ctx.reg(1))) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutexattr_getprotocol", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_mutexattrs.find(a);
            int rc = (it != g_mutexattrs.end() && out) ? ::pthread_mutexattr_getprotocol(it->second, out) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutexattr_setprotocol", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_mutexattrs.find(a);
            int rc = it != g_mutexattrs.end()
                ? ::pthread_mutexattr_setprotocol(it->second, static_cast<int>(ctx.reg(1))) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_init", [](GuestThreadContext& ctx) {
            uintptr_t m_addr = strip_a64_tbi(ctx.reg(0));
            uintptr_t a_addr = strip_a64_tbi(ctx.reg(1));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            const pthread_mutexattr_t* ha = nullptr;
            if (a_addr) {
                if (auto it = g_mutexattrs.find(a_addr); it != g_mutexattrs.end()) ha = it->second;
            }
            auto* m = new pthread_mutex_t;
            int rc = ::pthread_mutex_init(m, ha);
            g_mutexes[m_addr] = m;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_destroy", [](GuestThreadContext& ctx) {
            uintptr_t m_addr = strip_a64_tbi(ctx.reg(0));
            pthread_mutex_t* m = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_mutexes.find(m_addr); it != g_mutexes.end()) {
                    m = it->second;
                    g_mutexes.erase(it);
                }
            }
            int rc = m ? ::pthread_mutex_destroy(m) : 0;
            delete m;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_lock", [](GuestThreadContext& ctx) {
            int rc = lock_guest_mutex(get_or_init_mutex(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_trylock", [](GuestThreadContext& ctx) {
            int rc = ::pthread_mutex_trylock(get_or_init_mutex(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_timedlock", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(1)));
            int rc = ::pthread_mutex_timedlock(get_or_init_mutex(strip_a64_tbi(ctx.reg(0))), ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_clocklock", [](GuestThreadContext& ctx) {
            const auto clk = static_cast<clockid_t>(ctx.reg(1));
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(2)));
            int rc = ::pthread_mutex_clocklock(get_or_init_mutex(strip_a64_tbi(ctx.reg(0))), clk, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_timedlock_monotonic_np", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(1)));
            int rc = ::pthread_mutex_clocklock(get_or_init_mutex(strip_a64_tbi(ctx.reg(0))),
                                               CLOCK_MONOTONIC, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_mutex_unlock", [](GuestThreadContext& ctx) {
            int rc = ::pthread_mutex_unlock(get_or_init_mutex(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_init", [](GuestThreadContext& ctx) {
            uintptr_t c_addr = strip_a64_tbi(ctx.reg(0));
            auto* c = new Arm64Condition;
            auto* attr = reinterpret_cast<const pthread_condattr_t*>(strip_a64_tbi(ctx.reg(1)));
            int rc = ::pthread_cond_init(&c->cv, attr);
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                g_conds[c_addr] = c;
            }
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_destroy", [](GuestThreadContext& ctx) {
            uintptr_t c_addr = strip_a64_tbi(ctx.reg(0));
            Arm64Condition* c = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_conds.find(c_addr); it != g_conds.end()) {
                    c = it->second;
                    g_conds.erase(it);
                }
            }
            int rc = c ? ::pthread_cond_destroy(&c->cv) : 0;
            delete c;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_wait", [](GuestThreadContext& ctx) {
            int rc = Arm64Signals::wait(get_or_init_cond(strip_a64_tbi(ctx.reg(0))),
                                         get_or_init_mutex(strip_a64_tbi(ctx.reg(1))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_timedwait", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(2)));
            int rc = ::pthread_cond_timedwait(&get_or_init_cond(strip_a64_tbi(ctx.reg(0)))->cv,
                                              get_or_init_mutex(strip_a64_tbi(ctx.reg(1))), ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_clockwait", [](GuestThreadContext& ctx) {
            const auto clk = static_cast<clockid_t>(ctx.reg(2));
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(3)));
            int rc = ::pthread_cond_clockwait(&get_or_init_cond(strip_a64_tbi(ctx.reg(0)))->cv,
                                              get_or_init_mutex(strip_a64_tbi(ctx.reg(1))), clk, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_timedwait_monotonic_np", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(2)));
            int rc = ::pthread_cond_clockwait(&get_or_init_cond(strip_a64_tbi(ctx.reg(0)))->cv,
                                              get_or_init_mutex(strip_a64_tbi(ctx.reg(1))),
                                              CLOCK_MONOTONIC, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_signal", [](GuestThreadContext& ctx) {
            int rc = get_or_init_cond(strip_a64_tbi(ctx.reg(0)))->notify(false);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_cond_broadcast", [](GuestThreadContext& ctx) {
            int rc = get_or_init_cond(strip_a64_tbi(ctx.reg(0)))->notify(true);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_init", [](GuestThreadContext& ctx) {
            uintptr_t r_addr = strip_a64_tbi(ctx.reg(0));
            auto* rw = new pthread_rwlock_t;
            int rc = ::pthread_rwlock_init(rw, nullptr);
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                g_rwlocks[r_addr] = rw;
            }
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_destroy", [](GuestThreadContext& ctx) {
            uintptr_t r_addr = strip_a64_tbi(ctx.reg(0));
            pthread_rwlock_t* rw = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_rwlocks.find(r_addr); it != g_rwlocks.end()) {
                    rw = it->second;
                    g_rwlocks.erase(it);
                }
            }
            int rc = rw ? ::pthread_rwlock_destroy(rw) : 0;
            delete rw;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_rdlock", [](GuestThreadContext& ctx) {
            int rc = ::pthread_rwlock_rdlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_tryrdlock", [](GuestThreadContext& ctx) {
            int rc = ::pthread_rwlock_tryrdlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_wrlock", [](GuestThreadContext& ctx) {
            int rc = ::pthread_rwlock_wrlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_trywrlock", [](GuestThreadContext& ctx) {
            int rc = ::pthread_rwlock_trywrlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_timedrdlock", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(1)));
            int rc = ::pthread_rwlock_timedrdlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))), ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_clockrdlock", [](GuestThreadContext& ctx) {
            const auto clk = static_cast<clockid_t>(ctx.reg(1));
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(2)));
            int rc = ::pthread_rwlock_clockrdlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))), clk, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_timedrdlock_monotonic_np", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(1)));
            int rc = ::pthread_rwlock_clockrdlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))),
                                                  CLOCK_MONOTONIC, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_timedwrlock", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(1)));
            int rc = ::pthread_rwlock_timedwrlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))), ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_clockwrlock", [](GuestThreadContext& ctx) {
            const auto clk = static_cast<clockid_t>(ctx.reg(1));
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(2)));
            int rc = ::pthread_rwlock_clockwrlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))), clk, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_timedwrlock_monotonic_np", [](GuestThreadContext& ctx) {
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(ctx.reg(1)));
            int rc = ::pthread_rwlock_clockwrlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))),
                                                  CLOCK_MONOTONIC, ts);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_rwlock_unlock", [](GuestThreadContext& ctx) {
            int rc = ::pthread_rwlock_unlock(get_or_init_rwlock(strip_a64_tbi(ctx.reg(0))));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        GuestThreadContext::set_thread_key_dtor_hook(&drain_a64_pthread_key_dtors);
        add_func("pthread_key_create", [](GuestThreadContext& ctx) {
            auto* out_key = reinterpret_cast<uint32_t*>(strip_a64_tbi(ctx.reg(0)));
            uint64_t dtor_pc = strip_a64_tbi(ctx.reg(1));
            if (!out_key) {
                ctx.set_reg(0, EINVAL);
                return;
            }
            std::lock_guard<std::mutex> lock(g_pt_mu);
            for (uint32_t k = 1; k < kMaxA64PthreadKeys; ++k) {
                if (!g_a64_keys[k].in_use) {
                    g_a64_keys[k].in_use = true;
                    g_a64_keys[k].dtor_pc = dtor_pc;
                    if (dtor_pc) dl::pin_address(dtor_pc);
                    g_a64_keys[k].generation = g_next_a64_key_gen++;
                    *out_key = k;
                    ctx.set_reg(0, 0);
                    return;
                }
            }
            ctx.set_reg(0, EAGAIN);
        });
        add_func("pthread_key_delete", [](GuestThreadContext& ctx) {
            uint32_t k = static_cast<uint32_t>(ctx.reg(0));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            if (k == 0 || k >= kMaxA64PthreadKeys || !g_a64_keys[k].in_use) {
                ctx.set_reg(0, EINVAL);
                return;
            }
            g_a64_keys[k].in_use = false;
            g_a64_keys[k].dtor_pc = 0;
            g_a64_keys[k].generation = g_next_a64_key_gen++;
            ctx.set_reg(0, 0);
        });
        add_func("pthread_getspecific", [](GuestThreadContext& ctx) {
            uint32_t k = static_cast<uint32_t>(ctx.reg(0));
            uint64_t live_gen = 0;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (k == 0 || k >= kMaxA64PthreadKeys || !g_a64_keys[k].in_use) {
                    ctx.set_reg(0, 0);
                    return;
                }
                live_gen = g_a64_keys[k].generation;
            }
            auto& kv = ctx.pthread_key_values();
            auto it = kv.find(k);
            if (it == kv.end() || it->second.generation != live_gen) {
                if (it != kv.end()) kv.erase(it);
                ctx.set_reg(0, 0);
                return;
            }
            ctx.set_reg(0, it->second.value);
        });
        add_func("pthread_setspecific", [](GuestThreadContext& ctx) {
            uint32_t k = static_cast<uint32_t>(ctx.reg(0));
            uint64_t val = ctx.reg(1);
            uint64_t live_gen = 0;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (k == 0 || k >= kMaxA64PthreadKeys || !g_a64_keys[k].in_use) {
                    ctx.set_reg(0, EINVAL);
                    return;
                }
                live_gen = g_a64_keys[k].generation;
            }
            auto& kv = ctx.pthread_key_values();
            if (val == 0) {
                kv.erase(k);
            } else {
                kv[k] = GuestPthreadKeyValue{val, live_gen};
            }
            ctx.set_reg(0, 0);
        });
        add_func("pthread_attr_init", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* ha = new A64PthreadAttr{};
            int rc = ::pthread_attr_init(&ha->host_attr);
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_attrs.find(a); it != g_attrs.end()) {
                    ::pthread_attr_destroy(&it->second->host_attr);
                    delete it->second;
                }
                g_attrs[a] = ha;
            }
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_attr_destroy", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            A64PthreadAttr* ha = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_attrs.find(a); it != g_attrs.end()) {
                    ha = it->second;
                    g_attrs.erase(it);
                }
            }
            int rc = ha ? ::pthread_attr_destroy(&ha->host_attr) : 0;
            delete ha;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_attr_getstacksize", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out_sz = reinterpret_cast<size_t*>(strip_a64_tbi(ctx.reg(1)));
            if (!out_sz) { ctx.set_reg(0, EINVAL); return; }
            std::lock_guard<std::mutex> lock(g_pt_mu);
            if (auto it = g_attrs.find(a); it != g_attrs.end()) {
                if (it->second->has_guest_stack) {
                    *out_sz = it->second->stack_size;
                    ctx.set_reg(0, 0);
                    return;
                }
                ctx.set_reg(0, static_cast<uint64_t>(::pthread_attr_getstacksize(&it->second->host_attr, out_sz)));
                return;
            }
            *out_sz = 8u << 20;
            ctx.set_reg(0, 0);
        });
        add_func("pthread_attr_getdetachstate", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out_state = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
            if (!out_state) { ctx.set_reg(0, EINVAL); return; }
            std::lock_guard<std::mutex> lock(g_pt_mu);
            if (auto it = g_attrs.find(a); it != g_attrs.end()) {
                ctx.set_reg(0, static_cast<uint64_t>(::pthread_attr_getdetachstate(&it->second->host_attr, out_state)));
                return;
            }
            *out_state = PTHREAD_CREATE_JOINABLE;
            ctx.set_reg(0, 0);
        });
        add_func("pthread_attr_getstack", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto** out_addr = reinterpret_cast<void**>(strip_a64_tbi(ctx.reg(1)));
            auto* out_sz = reinterpret_cast<size_t*>(strip_a64_tbi(ctx.reg(2)));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            if (auto it = g_attrs.find(a); it != g_attrs.end()) {
                if (it->second->has_guest_stack) {
                    if (out_addr) *out_addr = it->second->stack_base;
                    if (out_sz) *out_sz = it->second->stack_size;
                    ctx.set_reg(0, 0);
                    return;
                }
                void* host_base = nullptr;
                size_t host_sz = 0;
                int rc = ::pthread_attr_getstack(&it->second->host_attr, &host_base, &host_sz);
                if (rc == 0 && host_base != nullptr && host_sz > 0) {
                    if (out_addr) *out_addr = host_base;
                    if (out_sz) *out_sz = host_sz;
                    ctx.set_reg(0, 0);
                    return;
                }
            }
            if (out_addr) *out_addr = ctx.guest_stack_base();
            if (out_sz) *out_sz = ctx.guest_stack_size();
            ctx.set_reg(0, 0);
        });
        add_func("pthread_attr_setstack", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            void* base = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(1)));
            size_t sz = static_cast<size_t>(ctx.reg(2));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_attrs.find(a);
            if (it == g_attrs.end() || !base || sz == 0) { ctx.set_reg(0, EINVAL); return; }
            it->second->has_guest_stack = true;
            it->second->stack_base = base;
            it->second->stack_size = sz;
            ctx.set_reg(0, 0);
        });
        add_func("pthread_attr_getguardsize", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out = reinterpret_cast<size_t*>(strip_a64_tbi(ctx.reg(1)));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_attrs.find(a);
            int rc = (it != g_attrs.end() && out) ? ::pthread_attr_getguardsize(&it->second->host_attr, out) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_attr_setguardsize", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_attrs.find(a);
            int rc = it != g_attrs.end()
                ? ::pthread_attr_setguardsize(&it->second->host_attr, static_cast<size_t>(ctx.reg(1))) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_attr_getinheritsched", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_attrs.find(a);
            int rc = (it != g_attrs.end() && out) ? ::pthread_attr_getinheritsched(&it->second->host_attr, out) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_attr_setinheritsched", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_attrs.find(a);
            int rc = it != g_attrs.end()
                ? ::pthread_attr_setinheritsched(&it->second->host_attr, static_cast<int>(ctx.reg(1))) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_attr_getscope", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            auto* out = reinterpret_cast<int*>(strip_a64_tbi(ctx.reg(1)));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_attrs.find(a);
            int rc = (it != g_attrs.end() && out) ? ::pthread_attr_getscope(&it->second->host_attr, out) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("pthread_attr_setscope", [](GuestThreadContext& ctx) {
            uintptr_t a = strip_a64_tbi(ctx.reg(0));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            auto it = g_attrs.find(a);
            int rc = it != g_attrs.end()
                ? ::pthread_attr_setscope(&it->second->host_attr, static_cast<int>(ctx.reg(1))) : EINVAL;
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        // ---- C11 <threads.h> thread/once/tss bindings (completing 25/25 C11 threads) ----
        add_func("thrd_create", [](GuestThreadContext& ctx) {
            auto* out_thr = reinterpret_cast<pthread_t*>(strip_a64_tbi(ctx.reg(0)));
            uint64_t start_pc = strip_a64_tbi(ctx.reg(1));
            uint64_t arg = ctx.reg(2);
            if (!out_thr || !start_pc) { ctx.set_reg(0, c11_threads_detail::kThrdError); return; }
            auto* payload = new A64PthreadStartPayload{start_pc, arg, dl::retain(start_pc)};
            int rc = ::pthread_create(out_thr, nullptr, &a64_pthread_trampoline, payload);
            if (rc != 0) {
                delete payload;
                ctx.set_reg(0, rc == ENOMEM ? c11_threads_detail::kThrdNomem : c11_threads_detail::kThrdError);
                return;
            }
            ctx.set_reg(0, c11_threads_detail::kThrdSuccess);
        });
        add_c("thrd_detach", +[](pthread_t thr) -> int {
            return ::pthread_detach(thr) == 0 ? c11_threads_detail::kThrdSuccess : c11_threads_detail::kThrdError;
        });
        add_c("thrd_join", +[](pthread_t thr, int* res) -> int {
            void* raw = nullptr;
            int rc = ::pthread_join(thr, &raw);
            if (rc != 0) return c11_threads_detail::kThrdError;
            if (res) *res = static_cast<int>(reinterpret_cast<intptr_t>(raw));
            return c11_threads_detail::kThrdSuccess;
        });
        add_c("thrd_exit", +[](int res) {
            GuestThreadContext::current().finish_thread_routine();
            ::pthread_exit(reinterpret_cast<void*>(static_cast<intptr_t>(res)));
        });
        add_func("call_once", &a64_pthread_once_handler);
        add_func("tss_create", [](GuestThreadContext& ctx) {
            auto* out_key = reinterpret_cast<uint32_t*>(strip_a64_tbi(ctx.reg(0)));
            uint64_t dtor_pc = strip_a64_tbi(ctx.reg(1));
            if (!out_key) { ctx.set_reg(0, c11_threads_detail::kThrdError); return; }
            std::lock_guard<std::mutex> lock(g_pt_mu);
            for (uint32_t k = 1; k < kMaxA64PthreadKeys; ++k) {
                if (!g_a64_keys[k].in_use) {
                    g_a64_keys[k].in_use = true;
                    g_a64_keys[k].dtor_pc = dtor_pc;
                    if (dtor_pc) dl::pin_address(dtor_pc);
                    g_a64_keys[k].generation = g_next_a64_key_gen++;
                    *out_key = k;
                    ctx.set_reg(0, c11_threads_detail::kThrdSuccess);
                    return;
                }
            }
            ctx.set_reg(0, c11_threads_detail::kThrdError);
        });
        add_func("tss_delete", [](GuestThreadContext& ctx) {
            uint32_t k = static_cast<uint32_t>(ctx.reg(0));
            std::lock_guard<std::mutex> lock(g_pt_mu);
            if (k > 0 && k < kMaxA64PthreadKeys && g_a64_keys[k].in_use) {
                g_a64_keys[k].in_use = false;
                g_a64_keys[k].dtor_pc = 0;
                g_a64_keys[k].generation = g_next_a64_key_gen++;
            }
        });
        add_func("tss_get", [](GuestThreadContext& ctx) {
            uint32_t k = static_cast<uint32_t>(ctx.reg(0));
            uint64_t live_gen = 0;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (k == 0 || k >= kMaxA64PthreadKeys || !g_a64_keys[k].in_use) {
                    ctx.set_reg(0, 0);
                    return;
                }
                live_gen = g_a64_keys[k].generation;
            }
            auto& kv = ctx.pthread_key_values();
            auto it = kv.find(k);
            if (it == kv.end() || it->second.generation != live_gen) {
                if (it != kv.end()) kv.erase(it);
                ctx.set_reg(0, 0);
                return;
            }
            ctx.set_reg(0, it->second.value);
        });
        add_func("tss_set", [](GuestThreadContext& ctx) {
            uint32_t k = static_cast<uint32_t>(ctx.reg(0));
            uint64_t val = ctx.reg(1);
            uint64_t live_gen = 0;
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (k == 0 || k >= kMaxA64PthreadKeys || !g_a64_keys[k].in_use) {
                    ctx.set_reg(0, c11_threads_detail::kThrdError);
                    return;
                }
                live_gen = g_a64_keys[k].generation;
            }
            auto& kv = ctx.pthread_key_values();
            if (val == 0) kv.erase(k);
            else kv[k] = GuestPthreadKeyValue{val, live_gen};
            ctx.set_reg(0, c11_threads_detail::kThrdSuccess);
        });
        add_func("pthread_getattr_np", [](GuestThreadContext& ctx) {
            pthread_t target = static_cast<pthread_t>(ctx.reg(0));
            uintptr_t a = strip_a64_tbi(ctx.reg(1));
            auto* ha = new A64PthreadAttr{};
            int rc = ::pthread_getattr_np(target, &ha->host_attr);
            if (rc != 0) {
                ::pthread_attr_init(&ha->host_attr);
            }
            GuestThreadIdentity id{};
            if (Arm64Engine::instance().lookup_thread_identity(target, &id)) {
                ha->has_guest_stack = true;
                ha->stack_base = id.stack_base;
                ha->stack_size = id.stack_size;
                rc = 0;
            }
            {
                std::lock_guard<std::mutex> lock(g_pt_mu);
                if (auto it = g_attrs.find(a); it != g_attrs.end()) {
                    ::pthread_attr_destroy(&it->second->host_attr);
                    delete it->second;
                }
                g_attrs[a] = ha;
            }
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });

        // ---- libdl.so & dl_iterate_phdr (for libc++_shared.so AArch64 C++ unwinding!) ----
        add_func("__cfi_shadow_size", [](GuestThreadContext& ctx) {
            ctx.set_reg(0, AArch64ElfLoader::instance().linker_state().shadow_size());
        });
        auto cfi = [](GuestThreadContext& ctx, bool diagnostic) {
            auto pc = strip_a64_tbi(ctx.reg(1));
            if (StubArena::instance().lookup_handler(pc, nullptr)) return;
            auto check = AArch64ElfLoader::instance().linker_state().check_for(pc);
            if (check) ctx.invoke_u64(check, ctx.reg(0), ctx.reg(1), diagnostic ? ctx.reg(2) : 0);
        };
        add_func("__cfi_slowpath", [cfi](GuestThreadContext& ctx) { cfi(ctx, false); });
        add_func("__cfi_slowpath_diag", [cfi](GuestThreadContext& ctx) { cfi(ctx, true); });
        add_func("dlopen", [](GuestThreadContext& ctx) {
            const char* name = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            int flags = static_cast<int>(ctx.reg(1));
            void* h = AArch64ElfLoader::instance().dlopen_guest(name, flags, nullptr, ctx.reg(30));
            ctx.set_reg(0, reinterpret_cast<uint64_t>(h));
        });
        add_func("android_dlopen_ext", [](GuestThreadContext& ctx) {
            const char* name = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(0)));
            int flags = static_cast<int>(ctx.reg(1));
            auto* ext = reinterpret_cast<const dl::ExtInfo*>(strip_a64_tbi(ctx.reg(2)));
            void* h = AArch64ElfLoader::instance().dlopen_guest(name, flags, ext, ctx.reg(30));
            ctx.set_reg(0, reinterpret_cast<uint64_t>(h));
        });
        add_func("android_create_namespace", [](GuestThreadContext& c) {
            auto str = [&](int n) { return reinterpret_cast<const char*>(strip_a64_tbi(c.reg(n))); };
            auto ns = AArch64ElfLoader::instance().linker_state().caller_namespace(c.reg(30));
            c.set_reg(0, uintptr_t(dl::create_namespace(str(0), str(1), str(2), c.reg(3), str(4),
                                                      reinterpret_cast<void*>(c.reg(5)), ns)));
        });
        add_func("android_link_namespaces", [](GuestThreadContext& c) {
            c.set_reg(0, dl::link_namespaces(reinterpret_cast<void*>(c.reg(0)),
                reinterpret_cast<void*>(c.reg(1)), reinterpret_cast<const char*>(strip_a64_tbi(c.reg(2)))));
        });
        add_func("android_get_exported_namespace", [](GuestThreadContext& c) {
            c.set_reg(0, uintptr_t(dl::exported_namespace(reinterpret_cast<const char*>(strip_a64_tbi(c.reg(0))))));
        });
        add_func("android_init_anonymous_namespace", [](GuestThreadContext& c) {
            c.set_reg(0, dl::init_anonymous_namespace(reinterpret_cast<const char*>(strip_a64_tbi(c.reg(0))),
                                                     reinterpret_cast<const char*>(strip_a64_tbi(c.reg(1)))));
        });
        add_func("dlsym", [](GuestThreadContext& ctx) {
            void* handle = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0)));
            const char* sym = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            uint64_t addr = AArch64ElfLoader::instance().dlsym_guest(handle, sym, nullptr, ctx.reg(30));
            if (!addr) compat::missing_symbol(sym, false);
            ctx.set_reg(0, addr);
        });
        add_func("dlvsym", [](GuestThreadContext& ctx) {
            void* handle = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0)));
            const char* sym = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(1)));
            auto* version = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
            uint64_t addr = AArch64ElfLoader::instance().dlsym_guest(handle, sym, version, ctx.reg(30));
            if (!addr) compat::missing_symbol(sym, true);
            ctx.set_reg(0, addr);
        });
        add_func("dlclose", [](GuestThreadContext& ctx) {
            void* handle = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(0)));
            int rc = AArch64ElfLoader::instance().dlclose_guest(handle, ctx.reg(30));
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("dlerror", [](GuestThreadContext& ctx) {
            const char* err = AArch64ElfLoader::instance().take_dlerror();
            ctx.set_reg(0, reinterpret_cast<uint64_t>(err));
        });
        add_func("dladdr", [](GuestThreadContext& ctx) {
            uint64_t addr = strip_a64_tbi(ctx.reg(0));
            auto* info = reinterpret_cast<Dl_info*>(strip_a64_tbi(ctx.reg(1)));
            int rc = AArch64ElfLoader::instance().dladdr_guest(addr, info);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });
        add_func("dl_iterate_phdr", [](GuestThreadContext& ctx) {
            uint64_t cb_pc = strip_a64_tbi(ctx.reg(0));
            uint64_t data = ctx.reg(1);
            int rc = AArch64ElfLoader::instance().dl_iterate_phdr_guest(cb_pc, data);
            ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
        });

        // Standard C99 float/double libm.so symbols are registered in register_ndk() via
        // shared src/guest/abi/arm64_libm.hpp.
    });
}

AbiSymbolResolution AArch64AbiRegistry::resolve(const char* name, const char* /*version*/) const {
    if (!name || name[0] == '\0') return {};
    auto it = g_a64_symbols.find(name);
    if (it != g_a64_symbols.end()) return it->second;
    if (std::strncmp(name, "gl", 2) == 0) return gl_symbol(name);
    return {};
}

void AArch64AbiRegistry::run_cxa_finalize(uint64_t dso_handle) {
    run_a64_cxa_finalize_impl(dso_handle);
}

void AArch64AbiRegistry::finalize_image(const GuestModule& module) {
    destructors.finalize_image(module, [](uintptr_t pc, uintptr_t arg) {
        GuestThreadContext::current().invoke_u64(pc, arg);
        return true;
    });
}

size_t AArch64AbiRegistry::symbol_count() const {
    return g_a64_symbols.size();
}

}  // namespace artlet::guest::translate
