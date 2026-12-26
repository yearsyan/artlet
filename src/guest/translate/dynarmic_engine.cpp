#include "guest/proc_maps.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/libdl.hpp"
#include "guest/translate/dynarmic_engine.hpp"
#include "guest/abi/arm64_signal.hpp"

#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <thread>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <dynarmic/interface/optimization_flags.h>

#include "guest/abi/guest_tls.hpp"
#include "guest/translate/lse_fallback.hpp"
#include "guest/translate/raw_syscall_aarch64.hpp"
#include "guest/translate/stub_arena.hpp"
#include "platform/pal.hpp"

namespace artlet::guest::translate {

namespace {

// AArch64 AT_HWCAP bits matching <asm/hwcap.h> (FP | ASIMD | AES | PMULL | SHA1 | SHA2 | CRC32)
constexpr uint64_t kHwcapFp = 1ull << 0;
constexpr uint64_t kHwcapAsimd = 1ull << 1;
constexpr uint64_t kHwcapAes = 1ull << 3;
constexpr uint64_t kHwcapPmull = 1ull << 4;
constexpr uint64_t kHwcapSha1 = 1ull << 5;
constexpr uint64_t kHwcapSha2 = 1ull << 6;
constexpr uint64_t kHwcapCrc32 = 1ull << 7;

std::optional<bool> parse_env_bool(const char* name) {
    const char* raw = std::getenv(name);
    if (!raw || raw[0] == '\0') return std::nullopt;
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "true") == 0 ||
        std::strcmp(raw, "TRUE") == 0 || std::strcmp(raw, "on") == 0 ||
        std::strcmp(raw, "ON") == 0) {
        return true;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "false") == 0 ||
        std::strcmp(raw, "FALSE") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0) {
        return false;
    }
    return std::nullopt;
}

uint64_t generate_stack_canary() {
    uint64_t canary = 0;
    if (::getrandom(&canary, sizeof(canary), 0) != static_cast<ssize_t>(sizeof(canary)) ||
        canary == 0) {
        canary = 0x5A3C96A5C35A6900ull ^
                 static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&canary));
    }
    // Keep lowest byte 0 (matching Bionic string-terminator stack guard hardening).
    return canary & ~0xFFull;
}

}  // namespace

// ----------------------------------------------------------------------------
// Arm64Engine
// ----------------------------------------------------------------------------

Arm64Engine& Arm64Engine::instance() {
    // Intentionally leaked singleton so live thread destructors during process shutdown
    // always find a valid ExclusiveMonitor and thread registry.
    static Arm64Engine* inst = new Arm64Engine();
    return *inst;
}

Arm64Engine::Arm64Engine() : monitor_(std::make_unique<Dynarmic::ExclusiveMonitor>(kMaxProcessorIds)) {
    // Populate processor IDs in cache-line-strided order so the first 256 concurrent ARM64
    // threads lease slots spaced by 8 (64 bytes apart in ExclusiveMonitor::exclusive_addresses
    // and 128 bytes apart in exclusive_values), avoiding cross-thread false sharing on LL/SC.
    free_processor_ids_.reserve(kMaxProcessorIds);
    static constexpr size_t kStride = 8;
    static constexpr size_t kPhaseOrder[kStride] = {7, 3, 5, 1, 6, 2, 4, 0};
    for (size_t phase : kPhaseOrder) {
        for (size_t base = kMaxProcessorIds; base > 0; base -= kStride) {
            const size_t id = (base - kStride) + phase;
            if (id < kMaxProcessorIds) {
                free_processor_ids_.push_back(id);
            }
        }
    }
}

void Arm64Engine::configure(const Arm64EngineConfig& cfg) {
    cfg_ = cfg;
}

bool Arm64Engine::ignore_global_monitor() const {
    if (auto strict = parse_env_bool("ARTLET_ARM64_STRICT_ATOMICS")) {
        return !*strict;
    }
    return cfg_.ignore_global_monitor;
}

bool Arm64Engine::fast_fp() const {
    if (auto strict = parse_env_bool("ARTLET_ARM64_STRICT_FP")) {
        return !*strict;
    }
    return cfg_.fast_fp;
}

uint64_t Arm64Engine::synthetic_hwcap() const {
    return kHwcapFp | kHwcapAsimd | kHwcapAes | kHwcapPmull | kHwcapSha1 | kHwcapSha2 | kHwcapCrc32;
}

size_t Arm64Engine::acquire_processor_id() {
    std::unique_lock<std::mutex> lock(proc_mu_);
    proc_cv_.wait(lock, [this]() { return !free_processor_ids_.empty(); });
    size_t id = free_processor_ids_.back();
    free_processor_ids_.pop_back();
    monitor_->ClearProcessor(id);
    return id;
}

void Arm64Engine::release_processor_id(size_t id) {
    if (id >= kMaxProcessorIds) return;
    monitor_->ClearProcessor(id);
    {
        std::lock_guard<std::mutex> lock(proc_mu_);
        free_processor_ids_.push_back(id);
    }
    proc_cv_.notify_one();
}

void Arm64Engine::register_thread_context(GuestThreadContext* ctx, pthread_t self,
                                          const GuestThreadIdentity& identity) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lock(threads_mu_);
    live_threads_.insert(ctx);
    thread_identities_[self] = identity;
}

void Arm64Engine::unregister_thread_context(GuestThreadContext* ctx, pthread_t self) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lock(threads_mu_);
    live_threads_.erase(ctx);
    thread_identities_.erase(self);
}

bool Arm64Engine::lookup_thread_identity(pthread_t thread, GuestThreadIdentity* out) const {
    if (!out) return false;
    std::lock_guard<std::mutex> lock(threads_mu_);
    auto it = thread_identities_.find(thread);
    if (it == thread_identities_.end()) return false;
    *out = it->second;
    return true;
}

void Arm64Engine::invalidate_code_range(uint64_t start, size_t length) {
    if (length == 0) return;
    const uint64_t ps = static_cast<uint64_t>(pal::page_size());
    const uint64_t aligned_start = strip_a64_tbi(start) & ~(ps - 1u);
    uint64_t raw_end = strip_a64_tbi(start);
    if (std::numeric_limits<uint64_t>::max() - raw_end < static_cast<uint64_t>(length)) {
        raw_end = std::numeric_limits<uint64_t>::max() & ~(ps - 1u);
    } else {
        raw_end += static_cast<uint64_t>(length);
    }
    uint64_t aligned_end =
        (raw_end + (ps - 1u) < raw_end) ? (std::numeric_limits<uint64_t>::max() & ~(ps - 1u))
                                        : ((raw_end + (ps - 1u)) & ~(ps - 1u));
    if (aligned_end <= aligned_start) return;
    const size_t aligned_len = static_cast<size_t>(aligned_end - aligned_start);

    std::lock_guard<std::mutex> lock(threads_mu_);
    for (GuestThreadContext* ctx : live_threads_) {
        if (ctx) {
            ctx->invalidate_code_range(aligned_start, aligned_len);
        }
    }
}

void* Arm64Engine::guest_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
    const int host_prot = prot & ~PROT_EXEC;
    const bool may_replace = (flags & MAP_FIXED) != 0;
    if (!may_replace) {
        void* p = ::mmap(addr, len, host_prot, flags, fd, off);
        procfs::mapped(p, len, prot, flags, fd, off);
        return p;
    }
    std::unique_lock<std::shared_mutex> map_lock(code_map_mu_);
    std::lock_guard lock(procfs::mapping_mutex());
    if (!procfs::mutable_range(addr, len)) return MAP_FAILED;
    void* p = ::mmap(addr, len, host_prot, flags, fd, off);
    if (p != MAP_FAILED && len > 0) {
        procfs::mapped(p, len, prot, flags, fd, off);
        invalidate_code_range(reinterpret_cast<uintptr_t>(p), len);
    }
    return p;
}

int Arm64Engine::guest_munmap(void* addr, size_t len) {
    std::unique_lock<std::shared_mutex> map_lock(code_map_mu_);
    std::lock_guard lock(procfs::mapping_mutex());
    if (!procfs::mutable_range(addr, len)) return -1;
    if (len > 0) {
        invalidate_code_range(reinterpret_cast<uintptr_t>(addr), len);
    }
    int rc = ::munmap(addr, len);
    if (!rc) procfs::unmapped(addr, len);
    return rc;
}

int Arm64Engine::guest_mprotect(void* addr, size_t len, int prot) {
    const int host_prot = prot & ~PROT_EXEC;
    std::unique_lock<std::shared_mutex> map_lock(code_map_mu_);
    std::lock_guard lock(procfs::mapping_mutex());
    if (!procfs::mutable_range(addr, len)) return -1;
    int rc = ::mprotect(addr, len, host_prot);
    if (rc == 0 && len > 0) {
        procfs::protected_range(addr, len, prot);
        invalidate_code_range(reinterpret_cast<uintptr_t>(addr), len);
    }
    return rc;
}

void* Arm64Engine::guest_mremap(void* old_addr, size_t old_size, size_t new_size, int flags,
                                void* new_addr) {
    std::unique_lock<std::shared_mutex> map_lock(code_map_mu_);
    std::lock_guard lock(procfs::mapping_mutex());
    if (!procfs::mutable_range(old_addr, old_size) ||
        ((flags & MREMAP_FIXED) && !procfs::mutable_range(new_addr, new_size))) return MAP_FAILED;
    void* p = nullptr;
#if defined(MREMAP_FIXED)
    if ((flags & MREMAP_FIXED) != 0) {
        p = ::mremap(old_addr, old_size, new_size, flags, new_addr);
    } else
#endif
    {
        p = ::mremap(old_addr, old_size, new_size, flags);
    }
    if (p != MAP_FAILED) {
        procfs::remapped(old_addr, old_size, p, new_size);
        if (old_size > 0) invalidate_code_range(reinterpret_cast<uintptr_t>(old_addr), old_size);
        if (new_size > 0) invalidate_code_range(reinterpret_cast<uintptr_t>(p), new_size);
    }
    return p;
}

size_t Arm64Engine::live_thread_count() const {
    std::lock_guard<std::mutex> lock(threads_mu_);
    return live_threads_.size();
}

// ----------------------------------------------------------------------------
// GuestThreadContext::Callbacks (Dynarmic::A64::UserCallbacks)
// ----------------------------------------------------------------------------

struct GuestThreadContext::Callbacks final : public Dynarmic::A64::UserCallbacks {
    Dynarmic::A64::Jit* jit = nullptr;
    size_t processor_id = 0;
    Dynarmic::ExclusiveMonitor* monitor = nullptr;
    uint32_t pending_svc = 0;
    uint64_t pending_svc_pc = 0;
    bool has_pending_svc = false;

    std::optional<uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        const uintptr_t addr = strip_a64_tbi(vaddr);
        if (addr < 4096 || (addr & 3u) != 0) {
            return std::nullopt;
        }
        std::shared_lock<std::shared_mutex> map_lock(Arm64Engine::instance().code_map_mutex());
        uint32_t insn = 0;
        std::memcpy(&insn, reinterpret_cast<const void*>(addr), sizeof(insn));
        // CNTVCT_EL0 shares the virtual CPU's monotonic epoch and frequency
        // with CNTPCT_EL0, which Dynarmic already reads through GetCNTPCT.
        if ((insn & ~31u) == 0xd53be040u) insn ^= 0x60;
        return insn;
    }

    uint8_t MemoryRead8(Dynarmic::A64::VAddr vaddr) override {
        uint8_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(strip_a64_tbi(vaddr)), sizeof(v));
        return v;
    }
    uint16_t MemoryRead16(Dynarmic::A64::VAddr vaddr) override {
        uint16_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(strip_a64_tbi(vaddr)), sizeof(v));
        return v;
    }
    uint32_t MemoryRead32(Dynarmic::A64::VAddr vaddr) override {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(strip_a64_tbi(vaddr)), sizeof(v));
        return v;
    }
    uint64_t MemoryRead64(Dynarmic::A64::VAddr vaddr) override {
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(strip_a64_tbi(vaddr)), sizeof(v));
        return v;
    }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr vaddr) override {
        Dynarmic::A64::Vector v{};
        std::memcpy(&v, reinterpret_cast<const void*>(strip_a64_tbi(vaddr)), sizeof(v));
        return v;
    }

    void MemoryWrite8(Dynarmic::A64::VAddr vaddr, uint8_t value) override {
        std::memcpy(reinterpret_cast<void*>(strip_a64_tbi(vaddr)), &value, sizeof(value));
    }
    void MemoryWrite16(Dynarmic::A64::VAddr vaddr, uint16_t value) override {
        std::memcpy(reinterpret_cast<void*>(strip_a64_tbi(vaddr)), &value, sizeof(value));
    }
    void MemoryWrite32(Dynarmic::A64::VAddr vaddr, uint32_t value) override {
        std::memcpy(reinterpret_cast<void*>(strip_a64_tbi(vaddr)), &value, sizeof(value));
    }
    void MemoryWrite64(Dynarmic::A64::VAddr vaddr, uint64_t value) override {
        std::memcpy(reinterpret_cast<void*>(strip_a64_tbi(vaddr)), &value, sizeof(value));
    }
    void MemoryWrite128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value) override {
        std::memcpy(reinterpret_cast<void*>(strip_a64_tbi(vaddr)), &value, sizeof(value));
    }

    void InterpreterFallback(Dynarmic::A64::VAddr pc, size_t num_instructions) override {
        if (!execute_a64_interpreter_fallback(*jit, pc, num_instructions, processor_id, monitor)) {
            std::abort();
        }
    }

    void CallSVC(uint32_t swi) override {
        pending_svc = swi;
        pending_svc_pc = jit->GetPC() - 4u;
        has_pending_svc = true;
        if (swi == kSvcHostCall) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined1);
        } else if (swi == kSvcReturnSentinel) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        } else if (swi == kSvcRawLinuxSyscall) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined3);
        } else if (swi == kSvcTlsDescDynamic) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined4);
        } else {
            std::fprintf(stderr, "[Artlet][ARM64] Unexpected SVC #0x%x at PC=0x%llx\n",
                         swi, static_cast<unsigned long long>(pending_svc_pc));
            std::abort();
        }
    }

    void ExceptionRaised(Dynarmic::A64::VAddr pc, Dynarmic::A64::Exception ex) override {
        if (ex == Dynarmic::A64::Exception::WaitForEvent) {
            // WFE is a hint. The guest rechecks its wait condition on return.
            std::this_thread::yield();
            return;
        }
        if (ex == Dynarmic::A64::Exception::Yield || ex == Dynarmic::A64::Exception::SendEvent ||
            ex == Dynarmic::A64::Exception::SendEventLocal) {
            return;
        }
        std::fprintf(stderr, "[Artlet][ARM64] Guest AArch64 exception=%d at PC=0x%llx\n",
                     static_cast<int>(ex), static_cast<unsigned long long>(pc));
        std::abort();
    }

    void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op,
                                         Dynarmic::A64::VAddr value) override {
        if (op == Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU) {
            uint64_t line = strip_a64_tbi(value) & ~63ull;
            Arm64Engine::instance().invalidate_code_range(line, 64);
        } else {
            jit->ClearCache();
        }
    }

    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1000000; }
    uint64_t GetCNTPCT() override {
        struct timespec ts{};
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    }
};

// ----------------------------------------------------------------------------
// GuestThreadContext
// ----------------------------------------------------------------------------

namespace {
std::atomic<void (*)(GuestThreadContext&)> g_thread_key_dtor_hook{nullptr};
std::atomic<void (*)()> g_thread_exit_jni_hook{nullptr};
}  // namespace

void GuestThreadContext::set_thread_key_dtor_hook(void (*hook)(GuestThreadContext&)) {
    g_thread_key_dtor_hook.store(hook, std::memory_order_release);
}

void GuestThreadContext::set_thread_exit_jni_hook(void (*hook)()) {
    g_thread_exit_jni_hook.store(hook, std::memory_order_release);
}

GuestThreadContext& GuestThreadContext::current() {
    thread_local GuestThreadContext tl_ctx;
    return tl_ctx;
}

GuestThreadContext::GuestThreadContext() {
    auto& engine = Arm64Engine::instance();
    processor_id_ = engine.acquire_processor_id();

    // Initialize Bionic AArch64 TCB: TPIDR_EL0 points at slot 0 (TLS_SLOT_DTV).
    std::memset(&tcb_, 0, sizeof(tcb_));
    tpidr_el0_ = tcb_.tpidr_el0_addr();
    tcb_.slot(1 /* TLS_SLOT_THREAD_ID */) = reinterpret_cast<uint64_t>(this);
    tcb_.slot(5 /* TLS_SLOT_STACK_GUARD */) = generate_stack_canary();

    // Allocate dedicated 1 MiB guarded guest stack (PROT_NONE guard pages at bottom & top).
    const size_t ps = pal::page_size();
    guest_stack_usable_size_ = (engine.guest_stack_bytes() + ps - 1) & ~(ps - 1);
    guest_stack_mmap_size_ = guest_stack_usable_size_ + 2 * ps;
    void* mem = ::mmap(nullptr, guest_stack_mmap_size_, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        std::fprintf(stderr, "[Artlet][ARM64] Failed to mmap guest stack\n");
        std::abort();
    }
    guest_stack_mmap_ = mem;
    guest_stack_usable_base_ = static_cast<uint8_t*>(mem) + ps;
    ::mprotect(mem, ps, PROT_NONE);
    ::mprotect(static_cast<uint8_t*>(mem) + ps + guest_stack_usable_size_, ps, PROT_NONE);

    callbacks_ = std::make_unique<Callbacks>();

    Dynarmic::A64::UserConfig cfg{};
    cfg.callbacks = callbacks_.get();
    cfg.processor_id = processor_id_;
    cfg.global_monitor = engine.global_monitor();
    cfg.tpidr_el0 = &tpidr_el0_;
    cfg.tpidrro_el0 = &tpidr_el0_;
    cfg.fastmem_pointer = std::optional<uintptr_t>{0};
    cfg.direct_host_memory = true;
    cfg.fastmem_address_space_bits = 56;
    cfg.silently_mirror_fastmem = true;
    cfg.fastmem_exclusive_access = true;
    cfg.recompile_on_fastmem_failure = false;
    cfg.check_halt_on_memory_access = false;
    cfg.enable_cycle_counting = false;
    cfg.wall_clock_cntpct = true;
    cfg.cntfrq_el0 = 1000000000u;  // Matches GetCNTPCT() CLOCK_MONOTONIC nanoseconds.
    cfg.code_cache_size = engine.per_thread_code_cache_bytes();

    const bool ignore_global_monitor = engine.ignore_global_monitor();
    const bool fast_fp = engine.fast_fp();
    cfg.optimizations = Dynarmic::all_safe_optimizations;
    if (ignore_global_monitor) {
        // fastmem_exclusive_access emits hardware x86_64 lock cmpxchg / lock cmpxchg16b, so
        // skipping the software global monitor eliminates both its single process-wide spinlock
        // and Dynarmic's inline unrolled O(kMaxProcessorIds) reservation scan (~36 KiB per stxr).
        cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    }
    if (fast_fp) {
        // Keep hardware FMA fused (do NOT set Unsafe_UnfuseFMA on x86_64 hosts with FMA),
        // while skipping NaN-payload slow-path branches, strict FRECPE/FRSQRTE error clamping,
        // and per-instruction ASIMD MXCSR switching.
        cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN |
                             Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP |
                             Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue;
    }
    cfg.unsafe_optimizations = (ignore_global_monitor || fast_fp);

    jit_ = std::make_unique<Dynarmic::A64::Jit>(cfg);
    callbacks_->jit = jit_.get();
    callbacks_->processor_id = processor_id_;
    // When Unsafe_IgnoreGlobalMonitor is active, LSE interpreter fallbacks already execute
    // hardware atomic_ref / __atomic_compare_exchange_n ops and should not serialize on the
    // global monitor spinlock either.
    callbacks_->monitor = ignore_global_monitor ? nullptr : engine.global_monitor();

    const uint64_t initial_sp =
        (reinterpret_cast<uint64_t>(guest_stack_usable_base_) + guest_stack_usable_size_ - 64u) &
        ~0xFull;
    jit_->SetSP(initial_sp);

    GuestThreadIdentity identity{};
    identity.tid = static_cast<pid_t>(::syscall(SYS_gettid));
    identity.stack_base = guest_stack_usable_base_;
    identity.stack_size = guest_stack_usable_size_;
    engine.register_thread_context(this, ::pthread_self(), identity);
}

GuestThreadContext::~GuestThreadContext() {
    // Run registered guest AArch64 TLS destructors and guest pthread_key destructors
    // while JIT & guest stack are still alive (allowing nested TLS dtor registration).
    run_guest_thread_atexit();
    if (auto hook = g_thread_key_dtor_hook.load(std::memory_order_acquire)) {
        hook(*this);
        // Drain any additional __cxa_thread_atexit registered by key destructors.
        run_guest_thread_atexit();
    }
    callbacks::finish_engine_thread();
    teardown_finished_ = true;
    if (auto jni_hook = g_thread_exit_jni_hook.load(std::memory_order_acquire)) {
        jni_hook();
    }

    auto& engine = Arm64Engine::instance();
    engine.unregister_thread_context(this, ::pthread_self());
    jit_.reset();
    callbacks_.reset();
    engine.release_processor_id(processor_id_);

    if (guest_stack_mmap_) {
        ::munmap(guest_stack_mmap_, guest_stack_mmap_size_);
        guest_stack_mmap_ = nullptr;
    }
}

void GuestThreadContext::register_guest_thread_atexit(uint64_t guest_dtor_pc,
                                                      uint64_t obj,
                                                      uint64_t dso_handle) {
    if (!guest_dtor_pc || teardown_finished_) return;
    thread_atexits_.push_back({guest_dtor_pc, obj, dl::retain(guest_dtor_pc, dso_handle)});
}

void GuestThreadContext::finish_thread_routine() {
    run_guest_thread_atexit();
    callbacks::drain_cleanups();
}

void GuestThreadContext::run_guest_thread_atexit() {
    // LIFO execution, supporting destructors that register additional destructors (bounded).
    constexpr size_t kMaxDtorInvocations = 4096;
    size_t count = 0;
    while (!thread_atexits_.empty() && count < kMaxDtorInvocations) {
        ThreadAtExit entry = thread_atexits_.back();
        thread_atexits_.pop_back();
        if (entry.dtor_pc != 0) {
            ++count;
            invoke_u64(entry.dtor_pc, entry.obj);
        }
    }
    thread_atexits_.clear();
}

void GuestThreadContext::invalidate_code_range(uint64_t start, size_t length) {
    if (jit_ && length > 0) {
        jit_->InvalidateCacheRange(start, length);
    }
}

void GuestThreadContext::clear_code_cache() {
    if (jit_) {
        jit_->ClearCache();
    }
}

A64Registers GuestThreadContext::snapshot_registers() const {
    A64Registers r{};
    r.x = jit_->GetRegisters();
    r.v = jit_->GetVectors();
    r.sp = jit_->GetSP();
    r.pc = jit_->GetPC();
    r.pstate = jit_->GetPstate();
    r.fpcr = jit_->GetFpcr();
    r.fpsr = jit_->GetFpsr();
    return r;
}

void GuestThreadContext::restore_registers(const A64Registers& r) {
    jit_->SetRegisters(r.x);
    jit_->SetVectors(r.v);
    jit_->SetSP(r.sp);
    jit_->SetPC(r.pc);
    jit_->SetPstate(r.pstate);
    jit_->SetFpcr(r.fpcr);
    jit_->SetFpsr(r.fpsr);
}

void GuestThreadContext::invoke_guest(uint64_t guest_pc, Aapcs64CallFrame& frame) {
    Arm64Signals::GuestEntry signal_entry;
    Arm64Signals::current().attach(this, [](void* ctx, uintptr_t handler, unsigned sig,
                                            const void* info, uint64_t mask) {
        auto* thread = static_cast<GuestThreadContext*>(ctx);
        Arm64SignalContext interrupted{};
        if (info) {
            auto r = thread->snapshot_registers();
            interrupted.capture(mask, r.x.data(), r.sp, r.pc, r.pstate, r.v.data(), r.fpsr, r.fpcr);
        }
        thread->invoke_u64(handler, sig, uintptr_t(info), info ? uintptr_t(&interrupted) : 0);
    });
    const A64Registers saved = snapshot_registers();
    const uint64_t prev_token = current_invoke_token_;
    current_invoke_token_ = next_invoke_token_++;

    // Reserve aligned space below current SP (16-byte aligned per AAPCS64) for any stack args.
    const size_t stack_bytes = ((frame.stack_args.size() * 8u) + 15u) & ~static_cast<size_t>(15u);
    uint64_t call_sp = ((saved.sp - 16u) & ~0xFull) - stack_bytes;
    if (!frame.stack_args.empty()) {
        std::memcpy(reinterpret_cast<void*>(call_sp), frame.stack_args.data(),
                    frame.stack_args.size() * 8u);
    }

    jit_->SetSP(call_sp);
    for (size_t i = 0; i < 8; ++i) {
        jit_->SetRegister(i, frame.x[i]);
        jit_->SetVector(i, frame.v[i]);
    }
    jit_->SetRegister(8, frame.x8_indirect_result);
    jit_->SetRegister(30, StubArena::instance().return_sentinel_pc());
    jit_->SetPC(strip_a64_tbi(guest_pc));

    auto& stubs = StubArena::instance();
    while (true) {
        const Dynarmic::HaltReason hr = jit_->Run();

        if (Dynarmic::Has(hr, Dynarmic::HaltReason::UserDefined2)) {
            jit_->ClearHalt(Dynarmic::HaltReason::UserDefined2);
            if (!callbacks_->has_pending_svc ||
                callbacks_->pending_svc_pc != stubs.return_sentinel_pc()) {
                std::fprintf(stderr,
                             "[Artlet][ARM64] Invalid return sentinel SVC at PC=0x%llx\n",
                             static_cast<unsigned long long>(callbacks_->pending_svc_pc));
                std::abort();
            }
            callbacks_->has_pending_svc = false;
            frame.ret_x[0] = jit_->GetRegister(0);
            frame.ret_x[1] = jit_->GetRegister(1);
            for (size_t i = 0; i < 4; ++i) {
                frame.ret_v[i] = jit_->GetVector(i);
            }
            break;
        }

        if (Dynarmic::Has(hr, Dynarmic::HaltReason::UserDefined1)) {
            jit_->ClearHalt(Dynarmic::HaltReason::UserDefined1);
            const uint64_t svc_pc = callbacks_->pending_svc_pc;
            callbacks_->has_pending_svc = false;

            const auto* handler = stubs.handler_at(svc_pc);
            if (!handler) {
                std::fprintf(stderr, "[Artlet][ARM64] Unregistered host-call stub at PC=0x%llx\n",
                             static_cast<unsigned long long>(svc_pc));
                std::abort();
            }
            const uint64_t return_lr = jit_->GetRegister(30);
            has_override_resume_pc_ = false;
            // Execute host handler OUTSIDE jit_->Run() so arbitrary Host -> Guest reentrancy works!
            Arm64Signals::current().poll();
            (*handler)(*this);
            if (has_override_resume_pc_) {
                has_override_resume_pc_ = false;
                jit_->SetPC(strip_a64_tbi(override_resume_pc_));
            } else {
                jit_->SetPC(strip_a64_tbi(return_lr));
            }
            continue;
        }

        if (Dynarmic::Has(hr, Dynarmic::HaltReason::UserDefined3)) {
            jit_->ClearHalt(Dynarmic::HaltReason::UserDefined3);
            const uint64_t next_pc = callbacks_->pending_svc_pc + 4u;
            callbacks_->has_pending_svc = false;
            handle_aarch64_raw_syscall(*this);
            jit_->SetPC(strip_a64_tbi(next_pc));
            continue;
        }

        if (Dynarmic::Has(hr, Dynarmic::HaltReason::UserDefined4)) {
            jit_->ClearHalt(Dynarmic::HaltReason::UserDefined4);
            const uint64_t return_lr = jit_->GetRegister(30);
            callbacks_->has_pending_svc = false;

            // AArch64 TLSDESC resolver ABI: x0 = GuestTlsDesc*, return (tls_addr - TPIDR_EL0) in x0,
            // preserving EVERY other GPR, SIMD register, and NZCV flag!
            const auto* desc = reinterpret_cast<const GuestTlsDesc*>(strip_a64_tbi(jit_->GetRegister(0)));
            const auto* arg = reinterpret_cast<const GuestTlsDescArg*>(strip_a64_tbi(desc->arg));
            void* tls_addr = GuestTlsRegistry::instance().get_tls_addr(arg->module_id, arg->offset);
            const uint64_t tp_rel =
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tls_addr) - tpidr_el0_);
            jit_->SetRegister(0, tp_rel);
            jit_->SetPC(strip_a64_tbi(return_lr));
            continue;
        }

        if (Dynarmic::Has(hr, Dynarmic::HaltReason::CacheInvalidation)) {
            continue;
        }

        std::fprintf(stderr, "[Artlet][ARM64] Unexpected HaltReason=0x%x at PC=0x%llx\n",
                     static_cast<unsigned>(hr), static_cast<unsigned long long>(jit_->GetPC()));
        std::abort();
    }

    current_invoke_token_ = prev_token;
    restore_registers(saved);
}

uint64_t GuestThreadContext::invoke_u64(uint64_t guest_pc,
                                        uint64_t a0,
                                        uint64_t a1,
                                        uint64_t a2,
                                        uint64_t a3,
                                        uint64_t a4,
                                        uint64_t a5) {
    Aapcs64CallFrame frame{};
    frame.x[0] = a0;
    frame.x[1] = a1;
    frame.x[2] = a2;
    frame.x[3] = a3;
    frame.x[4] = a4;
    frame.x[5] = a5;
    invoke_guest(guest_pc, frame);
    return frame.ret_x[0];
}

uint64_t GuestThreadContext::reg(size_t idx) const { return jit_->GetRegister(idx); }
void GuestThreadContext::set_reg(size_t idx, uint64_t val) { jit_->SetRegister(idx, val); }
A64Vector GuestThreadContext::vec(size_t idx) const { return jit_->GetVector(idx); }
void GuestThreadContext::set_vec(size_t idx, A64Vector val) { jit_->SetVector(idx, val); }
uint64_t GuestThreadContext::sp() const { return jit_->GetSP(); }
void GuestThreadContext::set_sp(uint64_t val) { jit_->SetSP(val); }
uint64_t GuestThreadContext::pc() const { return jit_->GetPC(); }
void GuestThreadContext::set_pc(uint64_t val) { jit_->SetPC(val); }
uint32_t GuestThreadContext::pstate() const { return jit_->GetPstate(); }
void GuestThreadContext::set_pstate(uint32_t val) { jit_->SetPstate(val); }
uint32_t GuestThreadContext::fpcr() const { return jit_->GetFpcr(); }
void GuestThreadContext::set_fpcr(uint32_t val) { jit_->SetFpcr(val); }
uint32_t GuestThreadContext::fpsr() const { return jit_->GetFpsr(); }
void GuestThreadContext::set_fpsr(uint32_t val) { jit_->SetFpsr(val); }

Aapcs64ArgCursor GuestThreadContext::make_vararg_cursor(int first_gr, int first_vr) const {
    std::array<uint64_t, 8> gprs{};
    std::array<A64Vector, 8> vrs{};
    for (size_t i = 0; i < 8; ++i) {
        gprs[i] = jit_->GetRegister(i);
        vrs[i] = jit_->GetVector(i);
    }
    return Aapcs64ArgCursor(gprs, vrs, jit_->GetSP(), first_gr, first_vr);
}

}  // namespace artlet::guest::translate
