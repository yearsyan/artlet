#pragma once

#include <pthread.h>
#include <sys/types.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "guest/translate/aapcs64.hpp"

namespace Dynarmic {
class ExclusiveMonitor;
namespace A64 {
class Jit;
}
}  // namespace Dynarmic

namespace artlet::guest::translate {

// Verified AOSP 17 Bionic AArch64 TLS slot layout (bionic/libc/platform/bionic/tls_defines.h):
//   MIN_TLS_SLOT = -3, MAX_TLS_SLOT = 7 (11 slots total).
//   TPIDR_EL0 points at slot 0 (TLS_SLOT_DTV), so:
//     [TPIDR_EL0 - 24] = TLS_SLOT_STACK_MTE (-3)
//     [TPIDR_EL0 - 16] = TLS_SLOT_NATIVE_BRIDGE_GUEST_STATE (-2)
//     [TPIDR_EL0 -  8] = TLS_SLOT_BIONIC_TLS (-1)
//     [TPIDR_EL0 +  0] = TLS_SLOT_DTV (0)
//     [TPIDR_EL0 +  8] = TLS_SLOT_THREAD_ID (1)
//     [TPIDR_EL0 + 16] = TLS_SLOT_APP (2)
//     [TPIDR_EL0 + 24] = TLS_SLOT_OPENGL (3)
//     [TPIDR_EL0 + 32] = TLS_SLOT_OPENGL_API (4)
//     [TPIDR_EL0 + 40] = TLS_SLOT_STACK_GUARD (5)
//     [TPIDR_EL0 + 48] = TLS_SLOT_SANITIZER (6)
//     [TPIDR_EL0 + 56] = TLS_SLOT_ART_THREAD_SELF (7)
struct alignas(64) BionicAArch64Tcb {
    static constexpr int kMinSlot = -3;
    static constexpr int kMaxSlot = 7;
    static constexpr size_t kZeroSlotIndex = 3;
    static constexpr size_t kNumSlots = 11;

    uint64_t slots[kNumSlots]{};

    uint64_t tpidr_el0_addr() const {
        return reinterpret_cast<uint64_t>(&slots[kZeroSlotIndex]);
    }
    uint64_t& slot(int bionic_slot) {
        return slots[static_cast<size_t>(bionic_slot - kMinSlot)];
    }
};

struct GuestTlsDesc {
    uint64_t resolver_pc = 0;
    uint64_t arg = 0;
};

static_assert(sizeof(GuestTlsDesc) == 16);

struct GuestPthreadKeyValue {
    uint64_t value = 0;
    uint64_t generation = 0;
};

struct GuestThreadIdentity {
    pid_t tid = 0;
    void* stack_base = nullptr;
    size_t stack_size = 0;
};

// Per-host-thread AArch64 execution context owning a Dynarmic::A64::Jit instance, leased
// ExclusiveMonitor processor ID, guarded guest stack, Bionic AArch64 TCB, and guest TLS dtors.
class GuestThreadContext {
public:
    GuestThreadContext();
    ~GuestThreadContext();

    GuestThreadContext(const GuestThreadContext&) = delete;
    GuestThreadContext& operator=(const GuestThreadContext&) = delete;

    // Returns the thread-local GuestThreadContext, lazily initializing it on first use.
    static GuestThreadContext& current();

    // Executes an AArch64 guest function at `guest_pc` using AAPCS64 calling convention.
    // Fully reentrant: host handlers invoked via SVC run OUTSIDE Dynarmic::A64::Jit::Run()
    // and may call invoke_guest() recursively to arbitrary depth.
    void invoke_guest(uint64_t guest_pc, Aapcs64CallFrame& frame);

    // Convenience helpers for common call patterns.
    uint64_t invoke_u64(uint64_t guest_pc, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                        uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0);

    // Live architectural register accessors (valid inside host SVC handlers).
    uint64_t reg(size_t idx) const;
    void set_reg(size_t idx, uint64_t val);
    A64Vector vec(size_t idx) const;
    void set_vec(size_t idx, A64Vector val);
    uint64_t sp() const;
    void set_sp(uint64_t val);
    uint64_t pc() const;
    void set_pc(uint64_t val);
    uint64_t lr() const { return reg(30); }
    void set_lr(uint64_t val) { set_reg(30, val); }
    uint32_t pstate() const;
    void set_pstate(uint32_t val);
    uint32_t fpcr() const;
    void set_fpcr(uint32_t val);
    uint32_t fpsr() const;
    void set_fpsr(uint32_t val);

    A64Registers snapshot_registers() const;
    void restore_registers(const A64Registers& regs);

    // Builds an Aapcs64ArgCursor starting at `(first_gr, first_vr)` from current live registers.
    Aapcs64ArgCursor make_vararg_cursor(int first_gr, int first_vr) const;

    uint64_t tpidr_el0() const { return tpidr_el0_; }
    BionicAArch64Tcb& tcb() { return tcb_; }
    void* guest_stack_base() const { return guest_stack_usable_base_; }
    size_t guest_stack_size() const { return guest_stack_usable_size_; }

    // Registers a guest AArch64 thread-local destructor (__cxa_thread_atexit_impl) to be
    // executed in LIFO order via invoke_guest() BEFORE this thread's JIT & stack tear down.
    void register_guest_thread_atexit(uint64_t guest_dtor_pc, uint64_t obj, uint64_t dso_handle);
    void finish_thread_routine();

    // Optional hooks invoked by ~GuestThreadContext() while JIT & guest stack are still alive.
    static void set_thread_key_dtor_hook(void (*hook)(GuestThreadContext&));
    static void set_thread_exit_jni_hook(void (*hook)());

    std::unordered_map<uint32_t, GuestPthreadKeyValue>& pthread_key_values() {
        return pthread_key_values_;
    }

    // Thread-safe cross-thread code-cache invalidation.
    void invalidate_code_range(uint64_t start, size_t length);
    void clear_code_cache();

    // Non-local jump support for AArch64 setjmp/longjmp:
    // Each invoke_guest() frame gets a unique token so cross-invocation longjmp is detected.
    uint64_t current_invoke_token() const { return current_invoke_token_; }
    void set_override_resume_pc(uint64_t pc) {
        has_override_resume_pc_ = true;
        override_resume_pc_ = pc;
    }

    size_t processor_id() const { return processor_id_; }

private:
    struct Callbacks;
    struct ThreadAtExit {
        uint64_t dtor_pc;
        uint64_t obj;
        std::shared_ptr<void> lease;
    };

    void run_guest_thread_atexit();

    size_t processor_id_ = 0;
    BionicAArch64Tcb tcb_{};
    uint64_t tpidr_el0_ = 0;

    void* guest_stack_mmap_ = nullptr;
    size_t guest_stack_mmap_size_ = 0;
    void* guest_stack_usable_base_ = nullptr;
    size_t guest_stack_usable_size_ = 0;

    std::unique_ptr<Callbacks> callbacks_;
    std::unique_ptr<Dynarmic::A64::Jit> jit_;

    bool has_override_resume_pc_ = false;
    uint64_t override_resume_pc_ = 0;
    uint64_t next_invoke_token_ = 1;
    uint64_t current_invoke_token_ = 0;

    std::vector<ThreadAtExit> thread_atexits_;
    std::unordered_map<uint32_t, GuestPthreadKeyValue> pthread_key_values_;
    bool teardown_finished_ = false;
};

struct Arm64EngineConfig {
    uint32_t logical_uid = 10000;
    uint32_t android_api_level = 37;
    size_t per_thread_code_cache_bytes = 32 * 1024 * 1024;
    size_t guest_stack_bytes = 1024 * 1024;
    // P0: Bypass Dynarmic's global ExclusiveMonitor spinlock and inline O(kMaxProcessorIds)
    // reservation scan on every stxr/stlxr/stxp/stlxp; fastmem_exclusive_access still executes
    // hardware x86_64 lock cmpxchg / lock cmpxchg16b for atomic correctness.
    // Can be overridden via ARTLET_ARM64_STRICT_ATOMICS=1 for strict software monitor emulation.
    bool ignore_global_monitor = true;
    // P1: Enable Dynarmic fast floating-point codegen (branchless AVX/FMA, reduced-error
    // FRECPE/FRSQRTE, and skip redundant ASIMD FPCR/MXCSR swaps).
    // Can be overridden via ARTLET_ARM64_STRICT_FP=1 for strict IEEE/ARM NaN & FPCR semantics.
    bool fast_fp = true;
};

// Process-wide ARM64->x86_64 execution engine coordinating the shared ExclusiveMonitor,
// bounded processor-ID lease pool, live thread contexts, and cross-thread code invalidation.
class Arm64Engine {
public:
    static constexpr size_t kMaxProcessorIds = 2048;

    static Arm64Engine& instance();

    void configure(const Arm64EngineConfig& cfg);
    uint32_t logical_uid() const { return cfg_.logical_uid; }
    uint32_t android_api_level() const { return cfg_.android_api_level; }
    size_t per_thread_code_cache_bytes() const { return cfg_.per_thread_code_cache_bytes; }
    size_t guest_stack_bytes() const { return cfg_.guest_stack_bytes; }
    bool ignore_global_monitor() const;
    bool fast_fp() const;

    // Synthetic AArch64 AT_HWCAP / AT_HWCAP2 advertised to guest libraries & IFUNC resolvers.
    // Intentionally withholds HWCAP_ATOMICS (LSE), PAC, and BTI so NDK outline-atomics stay on
    // JIT-compiled LL/SC while LSE fallback still covers hard-coded -march=armv8.1-a binaries.
    uint64_t synthetic_hwcap() const;
    uint64_t synthetic_hwcap2() const { return 0; }

    Dynarmic::ExclusiveMonitor* global_monitor() const { return monitor_.get(); }

    size_t acquire_processor_id();
    void release_processor_id(size_t id);

    void register_thread_context(GuestThreadContext* ctx, pthread_t self,
                                 const GuestThreadIdentity& identity);
    void unregister_thread_context(GuestThreadContext* ctx, pthread_t self);
    bool lookup_thread_identity(pthread_t thread, GuestThreadIdentity* out) const;

    // Synchronizes JIT code fetching (shared lock) against guest mapping changes (unique lock).
    std::shared_mutex& code_map_mutex() { return code_map_mu_; }

    // Centralized guest memory-mapping mutations: enforce Host-NX (strip PROT_EXEC),
    // synchronize against concurrent JIT translation, and invalidate page-rounded code ranges.
    void* guest_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off);
    int guest_munmap(void* addr, size_t len);
    int guest_mprotect(void* addr, size_t len, int prot);
    void* guest_mremap(void* old_addr, size_t old_size, size_t new_size, int flags, void* new_addr);

    // Invalidates translated x86_64 code covering the full page-rounded range [start, start + length)
    // across all live threads.
    void invalidate_code_range(uint64_t start, size_t length);

    size_t live_thread_count() const;

private:
    Arm64Engine();

    Arm64EngineConfig cfg_{};
    std::unique_ptr<Dynarmic::ExclusiveMonitor> monitor_;

    mutable std::mutex proc_mu_;
    std::condition_variable proc_cv_;
    std::vector<size_t> free_processor_ids_;

    mutable std::shared_mutex code_map_mu_;

    mutable std::mutex threads_mu_;
    std::unordered_set<GuestThreadContext*> live_threads_;
    std::unordered_map<pthread_t, GuestThreadIdentity> thread_identities_;
};

}  // namespace artlet::guest::translate
