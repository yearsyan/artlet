#include "guest/compatibility.hpp"
#include "guest/libdl.hpp"
#include "guest/rewriter/rewriter.hpp"
#include "guest/rewriter/code.hpp"
#include "guest/rewriter/dispatch.h"
#include "guest/rewriter/platform.hpp"
#include "guest/translate/aapcs64.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/guest_process.hpp"
#include "platform/startup_trace.hpp"
#include "guest/abi/bionic_system.hpp"

#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

namespace artlet::guest::a64 {
// AArch64 unwinders inspect instructions around the outermost LR to
// recognize signal frames. Give them readable padding on both sides of
// the return marker. It is never registered as executable guest code.
alignas(16) static constexpr uint32_t kReturnWords[8]{};
const uintptr_t Rewriter::kReturn = reinterpret_cast<uintptr_t>(kReturnWords + 4);

extern "C" {
alignas(64) std::atomic<uint64_t> artlet_a64_signal_hints[1u << ARTLET_A64_HINT_BITS]{};
}
static_assert(sizeof(std::atomic<uint64_t>) == 8);

namespace {

std::atomic<uint64_t>* signal_hint() {
    uintptr_t tp;
    asm("mrs %0, tpidrro_el0" : "=r"(tp));
    const auto bucket = (tp >> ARTLET_A64_HINT_SHIFT) & ((1u << ARTLET_A64_HINT_BITS) - 1);
    return &artlet_a64_signal_hints[bucket];
}

// Keep one demand-paged MAP_JIT reservation. AArch64 B has a signed imm26
// scaled by four, so every instruction can reach its own segment's stubs.
// Distant direct links use the edge's gateway address instead of a B immediate.
constexpr size_t kSegmentSize = 128u << 20;
constexpr size_t kCodePerSegment = 120u << 20;
constexpr size_t kSegmentCount = 4;
constexpr size_t kCapacity = kSegmentSize * kSegmentCount;

extern "C" Result artlet_a64_enter(const Arguments*, void*, uintptr_t*, uintptr_t);
extern "C" void artlet_a64_exit_unaligned();
extern "C" void artlet_a64_return_unaligned();
static_assert(sizeof(Arguments) == 144 && offsetof(Arguments, stack) == 128 &&
              offsetof(Arguments, slots) == 136);
static_assert(offsetof(Registers, resume_sp) == 248 &&
              offsetof(Registers, nzcv) == 256 && offsetof(Registers, host_sp) == 280 &&
              offsetof(Registers, q) == 288 && offsetof(Registers, guest_sp_pad) == 800 &&
              sizeof(Registers) == 816);

constexpr uint32_t kRetUnalignedMagic = 0x52455455u; // 'RETU'

struct UnalignedTrap {
    static constexpr uint32_t kNone = 0;
    static constexpr uint32_t kEdge = 1;
    static constexpr uint32_t kLiteral = 2;
    static constexpr uint32_t kRetMismatch = 3;

    uint64_t x16 = 0;
    uint64_t x17 = 0;
    uint64_t guest_sp = 0;
    uint64_t edge = 0;
    uint32_t kind = kNone;
};
static_assert(offsetof(UnalignedTrap, x16) == 0 && offsetof(UnalignedTrap, x17) == 8 &&
              offsetof(UnalignedTrap, guest_sp) == 16 && offsetof(UnalignedTrap, edge) == 24);

struct Invocation;
struct ThreadState {
    uintptr_t guest_tp;
    Invocation* invocation;
    uint64_t x18 = 0;
    uint64_t saved = 0;
};
static_assert(offsetof(ThreadState, guest_tp) == 0 && offsetof(ThreadState, x18) == 16 &&
              offsetof(ThreadState, saved) == 24);

struct Invocation {
    Rewriter::Impl& engine;
    std::string& error;
    uintptr_t host_sp = 0;
    uintptr_t arena_base = 0;
    UnalignedTrap trap{};
    const Registers* interrupted = nullptr;
    uintptr_t guest_pc = 0;
    ThreadState thread{Rewriter::thread_pointer(), this};
};
thread_local Invocation* current;

// Async-signal-safe per-thread Invocation lookup via pthread TSD (read-only from tpidrro_el0)
// for SIGBUS / BUS_ADRALN recovery on unaligned guest SP exits and literal-load spills.
std::atomic<bool> g_inv_key_ready{false};
pthread_key_t g_inv_key{};
unsigned g_thread_slot = UINT32_MAX;
std::once_flag g_inv_key_once;
std::once_flag g_sigbus_once;
struct sigaction g_prev_sigbus{};
std::atomic<bool> g_prev_sigbus_reset{false};

struct ArtSigchainAction {
    bool (*sc_sigaction)(int, siginfo_t*, void*);
    sigset_t sc_mask;
    uint64_t sc_flags;
};
static_assert(sizeof(ArtSigchainAction) == 24 && offsetof(ArtSigchainAction, sc_mask) == 8 &&
              offsetof(ArtSigchainAction, sc_flags) == 16);

using AddSpecialSignalHandlerFnPtr = void (*)(int, ArtSigchainAction*);
std::atomic<AddSpecialSignalHandlerFnPtr> g_art_sigchain_add{nullptr};

void init_signal_invocation_key() {
    std::call_once(g_inv_key_once, [] {
        if (pthread_key_create(&g_inv_key, nullptr) == 0) {
            // Darwin arm64 uses a word-indexed TSD array. Verify our own newly
            // allocated slot against pthreads before emitting direct loads.
            // Unknown layouts and keys outside the LDR immediate use resolve().
            if (g_inv_key < kThreadSlotLimit && pthread_setspecific(g_inv_key, &g_inv_key) == 0) {
                uintptr_t base;
                asm("mrs %0, tpidrro_el0" : "=r"(base));
                const auto address = (base & ~uintptr_t(7)) + sizeof(void*) * g_inv_key;
                void* value = nullptr;
                vm_size_t size = 0;
                if (vm_read_overwrite(mach_task_self(), address, sizeof(value),
                                      reinterpret_cast<vm_address_t>(&value), &size) == KERN_SUCCESS &&
                    size == sizeof(value) && value == &g_inv_key) {
                    g_thread_slot = static_cast<unsigned>(g_inv_key);
                }
                pthread_setspecific(g_inv_key, nullptr);
            }
            g_inv_key_ready.store(true, std::memory_order_release);
        }
    });
}

bool set_signal_invocation(Invocation* inv, std::string& error) {
    init_signal_invocation_key();
    if (!g_inv_key_ready.load(std::memory_order_acquire) ||
        pthread_setspecific(g_inv_key, &inv->thread) != 0) {
        error = "cannot configure thread-local rewriter signal state";
        return false;
    }
    return true;
}

void restore_signal_invocation(Invocation* prev) noexcept {
    if (g_inv_key_ready.load(std::memory_order_acquire)) {
        pthread_setspecific(g_inv_key, prev ? &prev->thread : nullptr);
    }
}

Invocation* get_signal_invocation() noexcept {
    if (!g_inv_key_ready.load(std::memory_order_acquire)) return nullptr;
    auto* state = static_cast<ThreadState*>(pthread_getspecific(g_inv_key));
    return state ? state->invocation : nullptr;
}

bool match_spilled_literal_load(const uint32_t* code, size_t max_words, size_t& load_words) noexcept {
    if (max_words < 4 || code[0] != 0xa9b747f0u) return false;
    // code[1] = MOVZ x16, #imm16
    if ((code[1] & 0xffe0001fu) != 0xd2800010u) return false;
    size_t i = 2;
    // 0..3 MOVK x16, #imm16, LSL #(16*n)
    while (i < max_words && i <= 4 && (code[i] & 0xff80001fu) == 0xf2800010u) ++i;
    if (i + 1 >= max_words) return false;
    const uint32_t ldr_op = code[i] & 0xffffffe0u;
    const bool valid_ldr =
        ldr_op == (0xb9400000u | (16u << 5)) || // ldr Wt, [x16]
        ldr_op == (0xf9400000u | (16u << 5)) || // ldr Xt, [x16]
        ldr_op == (0xb9800000u | (16u << 5)) || // ldrsw Xt, [x16]
        ldr_op == (0xbd400000u | (16u << 5)) || // ldr St, [x16]
        ldr_op == (0xfd400000u | (16u << 5)) || // ldr Dt, [x16]
        ldr_op == (0x3dc00000u | (16u << 5));   // ldr Qt, [x16]
    if (!valid_ldr || code[i + 1] != 0xa8c947f0u) return false;
    load_words = i;
    return true;
}

// AArch64 hardware permits unaligned SP across arithmetic and branches as long as
// guest code never uses [sp] directly (e.g. libhevc's `sub sp, sp, #0x84`).
// Rewriter exits and spilled literal loads push x16/x17 onto guest SP (`kPushIp`),
// raising SIGBUS / BUS_ADRALN when SP is misaligned. Redirect cleanly to
// `_artlet_a64_exit_unaligned` without writing to stack memory inside the signal
// handler (preserving XNU's live signal frame when no sigaltstack is active).
bool handle_unaligned_sp_sigbus(int sig, siginfo_t* info, void* uctx_raw) noexcept {
    if (sig != SIGBUS || !info || info->si_code != BUS_ADRALN || !uctx_raw) return false;
    auto* uctx = static_cast<ucontext_t*>(uctx_raw);
    if (!uctx->uc_mcontext) return false;
    auto& ss = uctx->uc_mcontext->__ss;
    const uintptr_t pc = static_cast<uintptr_t>(ss.__pc);
    const uintptr_t sp = static_cast<uintptr_t>(ss.__sp);
    if (sp < 0x10000 || (sp & 15u) == 0 || (pc & 3u) != 0) return false;

    Invocation* inv = get_signal_invocation();
    if (!inv || !inv->arena_base || inv->trap.guest_sp != 0) return false;
    if (pc < inv->arena_base || pc >= inv->arena_base + kCapacity) return false;
    const size_t avail_bytes = (inv->arena_base + kCapacity) - pc;
    if (avail_bytes < 16) return false;

    const auto* code = reinterpret_cast<const uint32_t*>(pc);
    if (code[0] != 0xa9b747f0u) return false;

    uint64_t guest_sp = sp;
    uint64_t edge_or_pc = 0;
    uint32_t kind = UnalignedTrap::kNone;

    if (avail_bytes >= 40 && code[1] == 0x10000070u &&
        code[2] == 0x580000d1u && code[3] == 0xd61f0220u) {
        // Standard edge() exit stub: kPushIp; adr x16, .+12; ldr x17, .+24; br x17
        edge_or_pc = pc + 16;
        kind = UnalignedTrap::kEdge;
    } else if (avail_bytes >= 56 && code[1] == (kReadThreadBase | 16u) &&
               code[kRegisterEdgeWords - 1] == kSkipRegisterEdge &&
               (code[kRegisterEdgeWords + 2] == uint32_t(Exit::Borrow) ||
                code[kRegisterEdgeWords + 2] == uint32_t(Exit::Release))) {
        edge_or_pc = pc + kRegisterEdgeWords * sizeof(uint32_t);
        kind = UnalignedTrap::kEdge;
    } else if (avail_bytes >= 52 && code[1] == 0x10000090u &&
               code[2] == 0xf9400a11u && code[3] == 0xd61f0220u &&
               code[12] == kRetUnalignedMagic && code[11] >= 1u && code[11] <= 15u) {
        // Unaligned return stub whose cached pad differs from the caller's alignment.
        // Undo word 0's `sub sp, sp, #stub_pad` to recover the exact caller SP.
        guest_sp = sp + code[11];
        std::memcpy(&edge_or_pc, code + 7, sizeof(edge_or_pc));
        kind = UnalignedTrap::kRetMismatch;
    } else {
        size_t load_words = 0;
        if (!match_spilled_literal_load(code, avail_bytes / 4, load_words)) return false;
        edge_or_pc = pc;
        kind = UnalignedTrap::kLiteral;
    }

    inv->trap.x16 = ss.__x[16];
    inv->trap.x17 = ss.__x[17];
    inv->trap.guest_sp = guest_sp;
    inv->trap.edge = edge_or_pc;
    inv->trap.kind = kind;

    ss.__sp = (guest_sp - Registers::kExitFrameBytes) & ~uintptr_t(15);
    ss.__x[16] = reinterpret_cast<uintptr_t>(&inv->trap);
    ss.__pc = reinterpret_cast<uintptr_t>(&artlet_a64_exit_unaligned);
    return true;
}

void posix_sigbus_handler(int sig, siginfo_t* info, void* uctx) {
    if (handle_unaligned_sp_sigbus(sig, info, uctx)) return;
    // On Darwin sa_handler and sa_sigaction share a union; check special dispositions first.
    const bool prev_is_special =
        g_prev_sigbus.sa_handler == SIG_DFL ||
        g_prev_sigbus.sa_handler == SIG_IGN ||
        g_prev_sigbus.sa_handler == nullptr;
    if (!prev_is_special) {
        bool invoke = true;
        if (g_prev_sigbus.sa_flags & SA_RESETHAND) {
            invoke = !g_prev_sigbus_reset.exchange(true, std::memory_order_acq_rel);
        } else if (g_prev_sigbus_reset.load(std::memory_order_acquire)) {
            invoke = false;
        }
        if (invoke) {
            if (g_prev_sigbus.sa_flags & SA_SIGINFO) {
                g_prev_sigbus.sa_sigaction(sig, info, uctx);
            } else {
                g_prev_sigbus.sa_handler(sig);
            }
            return;
        }
    } else if (!g_prev_sigbus_reset.load(std::memory_order_acquire) &&
               g_prev_sigbus.sa_handler == SIG_IGN) {
        return;
    }

    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    ::sigaction(SIGBUS, &dfl, nullptr);
    sigset_t unblock{};
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGBUS);
    pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
    pthread_kill(pthread_self(), SIGBUS);
}

void install_unaligned_sp_sigbus_handler() {
    init_signal_invocation_key();
    std::call_once(g_sigbus_once, [] {
        if (auto* add_special = g_art_sigchain_add.load(std::memory_order_acquire)) {
            ArtSigchainAction sa{};
            sa.sc_sigaction = &handle_unaligned_sp_sigbus;
            // ART's sigchain installs sc_mask via SIG_SETMASK; keep all non-crash signals
            // (including ART-blocked SIGQUIT/SIGUSR1) masked while our handler runs.
            sigfillset(&sa.sc_mask);
            sigdelset(&sa.sc_mask, SIGSEGV);
            sigdelset(&sa.sc_mask, SIGBUS);
            sigdelset(&sa.sc_mask, SIGILL);
            sigdelset(&sa.sc_mask, SIGABRT);
            sigdelset(&sa.sc_mask, SIGFPE);
            sa.sc_flags = 0;
            add_special(SIGBUS, &sa);
            return;
        }
        ::sigaction(SIGBUS, nullptr, &g_prev_sigbus);
        const bool has_prev_handler =
            g_prev_sigbus.sa_handler != SIG_DFL &&
            g_prev_sigbus.sa_handler != SIG_IGN &&
            g_prev_sigbus.sa_handler != nullptr;
        struct sigaction act{};
        act.sa_sigaction = &posix_sigbus_handler;
        if (has_prev_handler) {
            act.sa_mask = g_prev_sigbus.sa_mask;
            act.sa_flags =
                (g_prev_sigbus.sa_flags & (SA_RESTART | SA_NODEFER | SA_NOCLDSTOP | SA_NOCLDWAIT)) |
                SA_SIGINFO | SA_ONSTACK;
        } else {
            sigemptyset(&act.sa_mask);
            act.sa_flags = SA_SIGINFO | SA_ONSTACK;
        }
        ::sigaction(SIGBUS, &act, nullptr);
    });
}
// A distinct per-thread Android thread pointer for initial-exec loads. This
// does not implement the dynamic ELF TLS module table.
alignas(16) thread_local uintptr_t slots[32]{};
thread_local bool slots_initialized = false;

// TLS_SLOT_THREAD_ID points at Bionic's writable pthread_internal_t. Clearing
// cached_pid through a Darwin pthread_t would overwrite the upper half of a
// link in libpthread's thread list. Keep the LP64 prefix and private storage
// for the rest of the Android 17 descriptor separate from host bookkeeping.
struct alignas(16) BionicThread {
    uintptr_t next, prev;
    int32_t tid;
    uint32_t cached_pid;
    std::byte reserved[1024 - 24];
};
static_assert(offsetof(BionicThread, tid) == 16 && offsetof(BionicThread, cached_pid) == 20);
thread_local BionicThread guest_thread{};

// Android's process-private WAIT / WAKE and their bitset variants. Test and enqueue under
// the same address-sharded lock. A timeout slice is also a safe point for guest signals.
int64_t futex(const uint64_t* args) {
    struct Waiter {
        uint32_t mask;
        std::condition_variable cv;
        bool ready = false;
    };
    constexpr size_t kFutexShards = 128;
    struct alignas(64) FutexShard {
        std::mutex mu;
        std::unordered_map<uint64_t, std::list<Waiter>> queues;
    };
    // Guest waiters can still be waking during host exit handlers. Their mutexes
    // and condition variables must remain valid for the lifetime of the process.
    static auto& shards = *new std::array<FutexShard, kFutexShards>;

    const auto addr = args[0];
    if (!addr || (addr & 3)) return -EINVAL;
    const unsigned op = unsigned(args[1]) & ~(128u | 256u);
    const bool realtime = args[1] & 256u;
    if (realtime && op != 9) return -38;
    const uint32_t mask = op == 9 || op == 10 ? uint32_t(args[5]) : UINT32_MAX;
    if (!mask) return -EINVAL;

    uint64_t h = addr >> 2;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    FutexShard& shard = shards[h & (kFutexShards - 1)];

    std::unique_lock lock(shard.mu);
    switch (op) {
        case 0: case 9: {
            if (__atomic_load_n(reinterpret_cast<uint32_t*>(addr), __ATOMIC_SEQ_CST) != uint32_t(args[2]))
                return -11;
            using namespace std::chrono;
            auto deadline = steady_clock::time_point::max();
            if (args[3]) {
                auto ts = *reinterpret_cast<const timespec*>(args[3]);
                if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) return -EINVAL;
                // WAIT_BITSET takes an absolute Linux clock time. Darwin's
                // steady_clock epoch need not equal CLOCK_MONOTONIC.
                auto now = steady_clock::now();
                timespec base{};
                if (op == 9) clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &base);
                __int128 delta = (__int128(ts.tv_sec) - base.tv_sec) * 1000000000 +
                                 ts.tv_nsec - base.tv_nsec;
                if (delta <= 0) return -110;
                if (delta < duration_cast<nanoseconds>(deadline - now).count())
                    deadline = now + nanoseconds(int64_t(delta));
            }
            auto& queue = shard.queues[addr];
            auto it = queue.emplace(queue.end());
            it->mask = mask;
            int status = 0;
            while (!it->ready) {
                auto now = steady_clock::now();
                if (now >= deadline) { status = -110; break; }
                it->cv.wait_until(lock, std::min(deadline, now + milliseconds(20)));
                if (it->ready) break;
                lock.unlock();
                bool interrupted = Arm64Signals::current().poll();
                lock.lock();
                if (interrupted && !it->ready) { status = -EINTR; break; }
            }
            // Re-lookup map entry after unlock/relock in case rehashing occurred.
            auto qit = shard.queues.find(addr);
            if (qit != shard.queues.end()) {
                qit->second.erase(it);
                if (qit->second.empty()) shard.queues.erase(qit);
            }
            return status;
        }
        case 1: case 10: {
            auto qit = shard.queues.find(addr);
            if (qit == shard.queues.end()) return 0;
            int count = 0;
            for (auto& waiter : qit->second) {
                if (count >= int(args[2])) break;
                if (waiter.ready || !(waiter.mask & mask)) continue;
                ++count;
                waiter.ready = true;
                waiter.cv.notify_one();
            }
            return count;
        }
        default: return -38;
    }
}

class Arena {
    struct Pool {
        size_t next = 0;
        std::multimap<size_t, uint8_t*> free;

        uint8_t* reuse(size_t size) {
            auto it = free.find(size);
            if (it == free.end()) return nullptr;
            auto* addr = it->second;
            free.erase(it);
            return addr;
        }
    };

public:
    ~Arena() { if (base_) munmap(base_, kCapacity); }

    uintptr_t base() const noexcept { return published_base_.load(std::memory_order_acquire); }

    uint32_t* publish(const Code& words, std::string& error) {
        if (!base_) {
            // Virtualized macOS ARM64 guests (e.g. Apple Virtualization.framework VMs)
            // may omit APRR hardware support and report pthread_jit_write_protect_supported_np() == 0;
            // on those systems MAP_JIT mappings remain simultaneously writable and executable.
            write_protect_ = pthread_jit_write_protect_supported_np() != 0;
            void* p = mmap(nullptr, kCapacity, PROT_READ | PROT_WRITE | PROT_EXEC,
                           MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
            if (p == MAP_FAILED) {
                error = std::string("cannot create rewriter MAP_JIT arena: ") + std::strerror(errno);
                return nullptr;
            }
            base_ = static_cast<uint8_t*>(p);
            published_base_.store(reinterpret_cast<uintptr_t>(base_), std::memory_order_release);
            install_unaligned_sp_sigbus_handler();
        }
        const size_t bytes = words.size() * sizeof(uint32_t);
        const size_t size = (bytes + 15) & ~size_t(15);
        auto* addr = code_.reuse(size);
        if (!addr) {
            size_t offset = code_.next;
            const size_t local = offset % kSegmentSize;
            if (size > kCodePerSegment - local) offset += kSegmentSize - local;
            if (offset >= kCapacity || size > kCodePerSegment) {
                error = "AArch64 code cache full";
                return nullptr;
            }
            addr = base_ + offset;
            code_.next = offset + size;
            used += size;
        }
        if (write_protect_) pthread_jit_write_protect_np(0);
        std::memcpy(addr, words.data(), bytes);
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(addr, bytes);
        return reinterpret_cast<uint32_t*>(addr);
    }

    // A resume stub branches to a block. A return stub is reached from an
    // edge. Both must stay near their owner even after recycling.
    uint8_t* alloc_stub(const void* owner, size_t size, std::string& error) {
        const auto offset = reinterpret_cast<uintptr_t>(owner) - reinterpret_cast<uintptr_t>(base_);
        if (offset >= kCapacity) {
            error = "AArch64 stub owner outside code cache";
            return nullptr;
        }
        const size_t segment = offset / kSegmentSize;
        auto& pool = stubs_[segment];
        if (auto* addr = pool.reuse(size)) return addr;
        if (size > kSegmentSize - kCodePerSegment - pool.next) {
            error = "AArch64 local stub pool full";
            return nullptr;
        }
        uint8_t* addr = base_ + segment * kSegmentSize + kCodePerSegment + pool.next;
        pool.next += size;
        used += size;
        return addr;
    }

    // Publish a 16-byte resume stub (`kPopIp; add sp, sp, #pad; b target_body`)
    // that restores an unaligned guest SP after an aligned exit without touching NZCV.
    uint32_t* publish_unaligned_stub(uint32_t* target_body, unsigned pad, std::string& error) {
        if (!base_ || pad == 0 || pad >= 16) return nullptr;
        constexpr size_t kStubSize = 16;
        uint8_t* addr = alloc_stub(target_body, kStubSize, error);
        if (!addr) return nullptr;
        auto* stub = reinterpret_cast<uint32_t*>(addr);
        const auto disp = (reinterpret_cast<intptr_t>(target_body) -
                           reinterpret_cast<intptr_t>(stub + 2)) / 4;
        if (disp < -(1LL << 25) || disp >= (1LL << 25)) {
            recycle(stub, kStubSize);
            error = "AArch64 unaligned resume target out of branch range";
            return nullptr;
        }
        const uint32_t words[4] = {
            0xa8c947f0u,                                   // ldp x16, x17, [sp], #144
            0x910003ffu | (pad << 10),                     // add sp, sp, #pad
            0x14000000u | (uint32_t(disp) & 0x03ffffffu),  // b target_body
            0xd503201fu,                                   // nop
        };
        if (write_protect_) pthread_jit_write_protect_np(0);
        std::memcpy(addr, words, sizeof(words));
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(addr, sizeof(words));
        return stub;
    }

    // Publish a 32-byte stub executing a spilled literal load (`movz/movk x16; ldr [x16]`)
    // in normal context on aligned SP, then restoring x16/x17 and the unaligned SP.
    uint32_t* publish_unaligned_literal_stub(const uint32_t* kpush_code, size_t load_words,
                                             unsigned pad, std::string& error) {
        if (!base_ || pad == 0 || pad >= 16 || load_words < 2 || load_words > 5) return nullptr;
        constexpr size_t kStubSize = 32;
        uint8_t* addr = alloc_stub(kpush_code, kStubSize, error);
        if (!addr) return nullptr;
        auto* stub = reinterpret_cast<uint32_t*>(addr);
        const uint32_t* resume_pc = kpush_code + load_words + 2;
        const size_t branch_idx = load_words + 2;
        const auto disp = (reinterpret_cast<intptr_t>(resume_pc) -
                           reinterpret_cast<intptr_t>(stub + branch_idx)) / 4;
        if (disp < -(1LL << 25) || disp >= (1LL << 25)) {
            recycle(stub, kStubSize);
            error = "AArch64 unaligned literal resume target out of branch range";
            return nullptr;
        }
        uint32_t words[8];
        for (uint32_t& w : words) w = 0xd503201fu; // nop
        for (size_t i = 0; i < load_words; ++i) words[i] = kpush_code[i + 1];
        words[load_words]     = 0xa8c947f0u;                                  // ldp x16, x17, [sp], #144
        words[load_words + 1] = 0x910003ffu | (pad << 10);                    // add sp, sp, #pad
        words[branch_idx]     = 0x14000000u | (uint32_t(disp) & 0x03ffffffu); // b resume_pc
        if (write_protect_) pthread_jit_write_protect_np(0);
        std::memcpy(addr, words, sizeof(words));
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(addr, sizeof(words));
        return stub;
    }

    // Publish a 64-byte signal-free fast-path return stub for an (edge, pad) pair.
    // The stub reads an atomic RetTarget* slot in host memory so polymorphic return
    // targets update lock-free without allocating new JIT stubs.
    uint32_t* publish_unaligned_ret_stub(const Edge* edge, const void* target_slot,
                                         unsigned pad, std::string& error) {
        if (!base_ || pad == 0 || pad >= 16) return nullptr;
        constexpr size_t kStubSize = 64;
        uint8_t* addr = alloc_stub(edge, kStubSize, error);
        if (!addr) return nullptr;
        uint32_t words[16]{};
        words[0] = 0xd10003ffu | (pad << 10);  // sub sp, sp, #pad
        words[1] = 0xa9b747f0u;                // stp x16, x17, [sp, #-144]!
        words[2] = 0x10000090u;                // adr x16, .+16 -> +0x18 (words[6])
        words[3] = 0xf9400a11u;                // ldr x17, [x16, #16] -> handler (words[10..11])
        words[4] = 0xd61f0220u;                // br x17
        words[5] = 0xd503201fu;                // nop
        const uint64_t slot_ptr = reinterpret_cast<uintptr_t>(target_slot);
        const uint64_t edge_ptr = reinterpret_cast<uintptr_t>(edge);
        const uint64_t handler_ptr = reinterpret_cast<uintptr_t>(&artlet_a64_return_unaligned);
        std::memcpy(&words[6],  &slot_ptr,    sizeof(slot_ptr));
        std::memcpy(&words[8],  &edge_ptr,    sizeof(edge_ptr));
        std::memcpy(&words[10], &handler_ptr, sizeof(handler_ptr));
        words[12] = pad;
        words[13] = kRetUnalignedMagic;
        if (write_protect_) pthread_jit_write_protect_np(0);
        std::memcpy(addr, words, sizeof(words));
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(addr, sizeof(words));
        return reinterpret_cast<uint32_t*>(addr);
    }

    // One aligned B -> B transition. Other threads can safely finish the old exit.
    bool link(const Edge* edge, uint32_t* body) {
        auto* slot = reinterpret_cast<uint32_t*>(const_cast<Edge*>(edge)) - 5;
        std::atomic_ref<uint32_t> word(*slot);
        if (word.load(std::memory_order_relaxed) != 0x14000001) return false;
        const auto displacement = (reinterpret_cast<intptr_t>(body) - reinterpret_cast<intptr_t>(slot)) / 4;
        if (displacement < -(1LL << 25) || displacement >= (1LL << 25)) {
            // An out-of-range direct edge can reuse its aligned gateway literal.
            // Its spill still executes, so enter at the restore prefix, not the body.
            if (edge->kind != Exit::Direct) return false;
            auto* literal = reinterpret_cast<uintptr_t*>(const_cast<Edge*>(edge) + 1);
            std::atomic_ref<uintptr_t> gateway(*literal);
            if (gateway.load(std::memory_order_relaxed) != uintptr_t(&artlet_a64_exit)) return false;
            long_links_.push_back(literal);
            if (write_protect_) pthread_jit_write_protect_np(0);
            gateway.store(uintptr_t(body - 1), std::memory_order_release);
            if (write_protect_) pthread_jit_write_protect_np(1);
            return true;
        }
        const auto branch = 0x14000000u | (uint32_t(displacement) & 0x03ffffffu);
        if (write_protect_) pthread_jit_write_protect_np(0);
        word.store(branch, std::memory_order_release);
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(slot, 4);
        links_.push_back(slot);
        return true;
    }

    // Atomically retarget an already-linked B slot (or reset it to `b .+4` when body == nullptr).
    bool relink(const Edge* edge, uint32_t* body) {
        auto* slot = reinterpret_cast<uint32_t*>(const_cast<Edge*>(edge)) - 5;
        uint32_t branch = 0x14000001u;
        if (body) {
            const auto displacement = (reinterpret_cast<intptr_t>(body) - reinterpret_cast<intptr_t>(slot)) / 4;
            if (displacement < -(1LL << 25) || displacement >= (1LL << 25)) return false;
            branch = 0x14000000u | (uint32_t(displacement) & 0x03ffffffu);
        }
        if (write_protect_) pthread_jit_write_protect_np(0);
        std::atomic_ref<uint32_t>(*slot).store(branch, std::memory_order_release);
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(slot, 4);
        return true;
    }

    // Direct B instructions bypass lookup, including cross-image branches.
    // Return them to their original dispatcher exits before recycling code.
    void unlink() {
        if (links_.empty() && long_links_.empty()) return;
        if (write_protect_) pthread_jit_write_protect_np(0);
        for (auto* literal : long_links_)
            std::atomic_ref<uintptr_t>(*literal).store(uintptr_t(&artlet_a64_exit), std::memory_order_release);
        for (auto* slot : links_)
            std::atomic_ref<uint32_t>(*slot).store(0x14000001u, std::memory_order_release);
        if (write_protect_) pthread_jit_write_protect_np(1);
        for (auto* slot : links_) sys_icache_invalidate(slot, 4);
        links_.clear();
        long_links_.clear();
    }

    void recycle(uint32_t* entry, size_t bytes) {
        auto* addr = reinterpret_cast<uint8_t*>(entry);
        const size_t offset = addr - base_;
        auto& pool = offset % kSegmentSize < kCodePerSegment ? code_ : stubs_[offset / kSegmentSize];
        pool.free.emplace((bytes + 15) & ~size_t(15), addr);
    }

    size_t used = 0;
private:
    std::vector<uintptr_t*> long_links_;
    std::vector<uint32_t*> links_;
    Pool code_;
    std::array<Pool, kSegmentCount> stubs_;
    uint8_t* base_ = nullptr;
    std::atomic<uintptr_t> published_base_{0};
    bool write_protect_ = false;
};

// Append-only segmented table of immutable import callables.
// Fast-path tokens occupy [kTokenBase - 4 * kMaxFastImports, kTokenBase - 4]; any
// overflow beyond kMaxFastImports falls back to a synchronized stable map.
struct ImportTable {
    static constexpr uintptr_t kTokenBase = uintptr_t(-4);
    static constexpr size_t kPageSize = 256;
    static constexpr size_t kMaxPages = 1024;
    static constexpr size_t kMaxFastImports = kPageSize * kMaxPages;
    struct Page {
        std::array<Import, kPageSize> slots;
    };

    mutable std::mutex write_mu;
    std::array<std::atomic<Page*>, kMaxPages> pages{};
    std::atomic<size_t> count{0};
    std::atomic<bool> has_overflow{false};
    std::unordered_map<uintptr_t, std::unique_ptr<Import>> overflow;

    ~ImportTable() {
        for (auto& p : pages) delete p.load(std::memory_order_relaxed);
    }

    uintptr_t add(Import fn) {
        std::lock_guard lock(write_mu);
        const size_t idx = count.load(std::memory_order_relaxed);
        const uintptr_t token = kTokenBase - 4 * (idx + 1);
        if (idx < kMaxFastImports) {
            const size_t page_idx = idx / kPageSize;
            const size_t slot_idx = idx % kPageSize;
            Page* page = pages[page_idx].load(std::memory_order_relaxed);
            if (!page) {
                page = new Page();
                pages[page_idx].store(page, std::memory_order_release);
            }
            page->slots[slot_idx] = std::move(fn);
        } else {
            overflow.emplace(token, std::make_unique<Import>(std::move(fn)));
            has_overflow.store(true, std::memory_order_release);
        }
        count.store(idx + 1, std::memory_order_release);
        return token;
    }

    const Import* find(uintptr_t token) const noexcept {
        if (token >= kTokenBase || (token & 3u) != 0) return nullptr;
        const uint64_t diff = static_cast<uint64_t>(kTokenBase - token);
        const uint64_t idx = (diff >> 2) - 1;
        const size_t n = count.load(std::memory_order_acquire);
        if (idx >= n) return nullptr;
        if (idx < kMaxFastImports) {
            const Page* page = pages[idx / kPageSize].load(std::memory_order_acquire);
            return &page->slots[idx % kPageSize];
        }
        if (!has_overflow.load(std::memory_order_acquire)) return nullptr;
        std::lock_guard lock(write_mu);
        auto it = overflow.find(token);
        return it != overflow.end() ? it->second.get() : nullptr;
    }
};

// Per-thread cache-line-isolated reader epoch and hot counters.
struct alignas(128) ReaderSlot {
    std::atomic<uint64_t> epoch{0};  // 0 = inactive, >0 = pinned epoch
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> syscalls{0};
    std::atomic<uint64_t> unsupported_syscalls{0};
    std::atomic<bool> alive{true};
    uint64_t seen_code_gen = 0;  // Owned exclusively by this thread
    uint32_t depth = 0;          // Owned exclusively by this thread
    // Capstone mutates its handle and instruction buffer. Allocate them only
    // for threads that miss the shared branch index.
    std::unique_ptr<Decoder> decoder;
    Code scratch;
};

struct ThreadSlotCache {
    uint64_t last_id = 0;
    std::shared_ptr<ReaderSlot> last_slot;
    std::unordered_map<uint64_t, std::shared_ptr<ReaderSlot>> slots;
    ~ThreadSlotCache() {
        for (auto& [_, s] : slots) {
            s->epoch.store(0, std::memory_order_seq_cst);
            s->alive.store(false, std::memory_order_release);
        }
    }
};

// Trivially destructible TLS handle so late re-entry from guest pthread TLS
// destructors after C++ thread_local teardown never accesses a destroyed cache.
thread_local ThreadSlotCache* tl_slot_cache = nullptr;
thread_local bool tl_slot_torn_down = false;
thread_local ReaderSlot* tl_active_slot = nullptr;
thread_local uint64_t tl_active_engine_id = 0;

struct ThreadSlotCacheGuard {
    ~ThreadSlotCacheGuard() {
        tl_slot_torn_down = true;
        delete tl_slot_cache;
        tl_slot_cache = nullptr;
    }
};

std::atomic<uint64_t> g_next_engine_id{1};

} // namespace

struct Rewriter::Impl {
    Rewriter& owner;
    const uint64_t engine_id;
    // Pin the guest instruction bytes through publication. Writers take
    // ranges_mu before mu, even for an invalidation that removes no blocks.
    mutable std::shared_mutex ranges_mu;
    mutable std::mutex mu;  // Arena, block publication, linking and retirement
    std::map<uintptr_t, uintptr_t> ranges;
    // Live host block intervals [start, end) inside arena, maintained under mu for stale-edge checks.
    std::map<uintptr_t, uintptr_t> live_host_blocks;
    explicit Impl(Rewriter& self) : owner(self), engine_id(g_next_engine_id.fetch_add(1, std::memory_order_relaxed)) {}
    // The branch gateways read this index without entering C++ and disturbing
    // a live LDXR reservation. Unlink nodes before retiring their storage.
    struct Block {
        uintptr_t pc;
        uint32_t* entry;
        std::atomic<Block*> next;
        size_t bytes;
        size_t guest_bytes;
    };
    static_assert(offsetof(Block, pc) == 0 && offsetof(Block, entry) == 8 && offsetof(Block, next) == 16);
    static_assert(std::atomic<Block*>::is_always_lock_free);
    static constexpr size_t kIndexSize = size_t{1} << ARTLET_A64_INDEX_BITS;
    std::atomic<Block*> targets[kIndexSize]{};
    // Sorted by guest PC so IC IVAU / invalidate_code / remove_code retire overlapping blocks
    // in O(log N + K) rather than scanning the whole translation cache under mu.
    std::map<uintptr_t, std::unique_ptr<Block>> blocks;
    size_t max_block_guest_bytes = 0;
    struct UnalignedStubKey {
        uintptr_t target_body;
        uint8_t pad;
        uint8_t kind; // 0 = block resume stub, 1 = spilled literal-load stub
        bool operator==(const UnalignedStubKey&) const = default;
    };
    struct UnalignedStubKeyHash {
        size_t operator()(const UnalignedStubKey& k) const noexcept {
            return std::hash<uintptr_t>{}(k.target_body) ^
                   ((size_t(k.pad) | (size_t(k.kind) << 8)) * 0x9e3779b97f4a7c15ULL);
        }
    };
    struct RetTarget {
        uint64_t lr = 0;
        uint32_t* stub = nullptr;
    };
    static_assert(offsetof(RetTarget, lr) == 0 && offsetof(RetTarget, stub) == 8);
    struct UnalignedStubEntry {
        uint32_t* stub = nullptr;
        size_t bytes = 0;
        std::unique_ptr<RetTarget> ret_target;
    };
    std::unordered_map<UnalignedStubKey, UnalignedStubEntry, UnalignedStubKeyHash> unaligned_stubs;
    struct UnalignedRetKey {
        const Edge* edge;
        uint8_t pad; // 1..15 -> bounded at <=15 stubs per RET edge
        bool operator==(const UnalignedRetKey&) const = default;
    };
    struct UnalignedRetKeyHash {
        size_t operator()(const UnalignedRetKey& k) const noexcept {
            return std::hash<const Edge*>{}(k.edge) ^ (size_t(k.pad) * 0x517cc1b727220a95ULL);
        }
    };
    struct UnalignedRetEntry {
        uint32_t* stub = nullptr;
        std::unique_ptr<std::atomic<const RetTarget*>> slot;
    };
    std::unordered_map<UnalignedRetKey, UnalignedRetEntry, UnalignedRetKeyHash> unaligned_ret_stubs;
    std::unordered_map<const Edge*, uint32_t*> active_ret_edge_stub;
    std::unordered_set<const Edge*> linked_ret_edges;
    struct RetiredStub {
        uint32_t* entry = nullptr;
        size_t bytes = 0;
    };
    struct RetiredBatch {
        uint64_t cutoff_epoch = 0;
        std::vector<std::unique_ptr<Block>> blocks;
        std::vector<RetiredStub> stubs;
        std::vector<std::unique_ptr<RetTarget>> ret_targets;
        std::vector<std::unique_ptr<std::atomic<const RetTarget*>>> ret_slots;
    };
    std::list<RetiredBatch> retired_batches;
    alignas(128) std::atomic<uint64_t> global_epoch{1};
    alignas(128) std::atomic<uint64_t> code_gen{1};
    alignas(128) std::atomic<uint64_t> unlink_gen{0};
    std::atomic<bool> pending{false};
    // Highest cutoff_epoch currently in retired_batches (0 when empty). Maintained under mu
    // so threads at global_epoch (> max_pending_cutoff) never contend on mu in ~Running()/resolve().
    std::atomic<uint64_t> max_pending_cutoff{0};

    mutable std::mutex slot_mu;
    mutable std::list<std::shared_ptr<ReaderSlot>> reader_slots;
    mutable uint64_t folded_hits = 0;
    mutable uint64_t folded_syscalls = 0;
    mutable uint64_t folded_unsupported_syscalls = 0;

    ImportTable imports;
    Arena arena;
    Statistics counters{};
    struct Callback {
        Rewriter* engine;
        uintptr_t pc;
        void* entry;
    };
    std::mutex callback_mu;
    std::map<uintptr_t, Callback> callbacks;

    std::atomic<Block*>& bucket(uintptr_t pc) {
        return targets[((pc ^ (pc >> ARTLET_A64_INDEX_BITS)) >> 2) & (kIndexSize - 1)];
    }

    // Fold exited slots under slot_mu (strict lock order: always mu -> slot_mu).
    uint64_t reap_and_min_epoch_locked() const {
        uint64_t min_active = UINT64_MAX;
        for (auto it = reader_slots.begin(); it != reader_slots.end();) {
            auto& s = *it;
            const uint64_t ep = s->epoch.load(std::memory_order_seq_cst);
            if (ep != 0) {
                if (ep < min_active) min_active = ep;
                ++it;
            } else if (!s->alive.load(std::memory_order_acquire)) {
                folded_hits += s->hits.load(std::memory_order_relaxed);
                folded_syscalls += s->syscalls.load(std::memory_order_relaxed);
                folded_unsupported_syscalls += s->unsupported_syscalls.load(std::memory_order_relaxed);
                it = reader_slots.erase(it);
            } else {
                ++it;
            }
        }
        return min_active;
    }

    std::shared_ptr<ReaderSlot> register_slot() {
        auto slot = std::make_shared<ReaderSlot>();
        std::lock_guard lock(slot_mu);
        (void)reap_and_min_epoch_locked();
        reader_slots.push_back(slot);
        return slot;
    }

    ReaderSlot* try_cached_slot() {
        if (tl_slot_torn_down) return nullptr;
        if (!tl_slot_cache) {
            tl_slot_cache = new ThreadSlotCache();
            thread_local ThreadSlotCacheGuard guard;
            (void)guard;
        }
        if (tl_slot_cache->last_id == engine_id && tl_slot_cache->last_slot) {
            return tl_slot_cache->last_slot.get();
        }
        auto it = tl_slot_cache->slots.find(engine_id);
        if (it == tl_slot_cache->slots.end()) {
            it = tl_slot_cache->slots.emplace(engine_id, register_slot()).first;
        }
        tl_slot_cache->last_id = engine_id;
        tl_slot_cache->last_slot = it->second;
        return it->second.get();
    }

    void ensure_icache_sync(ReaderSlot& slot) const noexcept {
        const uint64_t cur = code_gen.load(std::memory_order_acquire);
        if (slot.seen_code_gen != cur) {
            asm volatile("isb" ::: "memory");
            slot.seen_code_gen = cur;
        }
    }

    // Advance this thread's reader epoch at a quiescent dispatcher boundary (no live host block
    // frame on stack) so long-running guest invocations allow retired translations to be recycled.
    // Returns the previous epoch if this slot actually advanced, or 0 if already up to date.
    uint64_t refresh_reader_epoch(ReaderSlot& slot) noexcept {
        const uint64_t cur = global_epoch.load(std::memory_order_acquire);
        const uint64_t prev = slot.epoch.load(std::memory_order_relaxed);
        if (prev == cur) {
            return 0;
        }
        uint64_t e = 0;
        do {
            e = global_epoch.load(std::memory_order_seq_cst);
            slot.epoch.store(e, std::memory_order_seq_cst);
        } while (global_epoch.load(std::memory_order_seq_cst) != e);
        ensure_icache_sync(slot);
        return prev;
    }

    void update_pending_locked() noexcept {
        if (retired_batches.empty()) {
            pending.store(false, std::memory_order_release);
            max_pending_cutoff.store(0, std::memory_order_seq_cst);
        } else {
            max_pending_cutoff.store(retired_batches.back().cutoff_epoch, std::memory_order_seq_cst);
            pending.store(true, std::memory_order_release);
        }
    }

    // Reclaim any retired batches whose cutoff epoch is strictly older than every active reader.
    // Must be called with mu held.
    void collect_locked() {
        uint64_t min_active = UINT64_MAX;
        {
            std::lock_guard slock(slot_mu);
            min_active = reap_and_min_epoch_locked();
        }
        for (auto bit = retired_batches.begin(); bit != retired_batches.end();) {
            if (bit->cutoff_epoch < min_active) {
                for (auto& node : bit->blocks) arena.recycle(node->entry, node->bytes);
                for (const auto& stub : bit->stubs) arena.recycle(stub.entry, stub.bytes);
                bit = retired_batches.erase(bit);
            } else {
                ++bit;
            }
        }
        update_pending_locked();
    }

    struct Running {
        Impl& impl;
        std::shared_ptr<ReaderSlot> temp_slot;
        ReaderSlot* slot = nullptr;
        ReaderSlot* prev_active = nullptr;
        uint64_t prev_engine_id = 0;
        explicit Running(Impl& owner)
            : impl(owner), prev_active(tl_active_slot), prev_engine_id(tl_active_engine_id) {
            slot = impl.try_cached_slot();
            if (!slot) {
                // Late re-entry during thread teardown (e.g. guest pthread TLS destructor):
                // allocate a temporary epoch-tracked slot that retires cleanly on exit.
                temp_slot = impl.register_slot();
                slot = temp_slot.get();
            }
            tl_active_slot = slot;
            tl_active_engine_id = impl.engine_id;
            if (slot->depth++ == 0) {
                uint64_t e = 0;
                do {
                    e = impl.global_epoch.load(std::memory_order_seq_cst);
                    slot->epoch.store(e, std::memory_order_seq_cst);
                } while (impl.global_epoch.load(std::memory_order_seq_cst) != e);
                impl.ensure_icache_sync(*slot);
            }
        }
        ~Running() {
            tl_active_slot = prev_active;
            tl_active_engine_id = prev_engine_id;
            if (--slot->depth == 0) {
                const uint64_t old_epoch = slot->epoch.load(std::memory_order_relaxed);
                slot->epoch.store(0, std::memory_order_seq_cst);
                if (temp_slot) {
                    slot->alive.store(false, std::memory_order_release);
                }
                if (old_epoch <= impl.max_pending_cutoff.load(std::memory_order_seq_cst)) {
                    if (std::unique_lock lock(impl.mu, std::try_to_lock); lock.owns_lock()) {
                        impl.collect_locked();
                    }
                }
            }
        }
    };

    size_t available(uintptr_t pc) const {
        auto i = ranges.upper_bound(pc);
        if (i == ranges.begin()) return 0;
        const auto end = std::prev(i)->second;
        return end > pc ? end - pc : 0;
    }

    bool is_live_host_edge_locked(const Edge* edge) const {
        const auto addr = reinterpret_cast<uintptr_t>(edge);
        auto it = live_host_blocks.upper_bound(addr);
        if (it == live_host_blocks.begin()) return false;
        const auto prev = std::prev(it);
        return addr >= prev->first + 5 * sizeof(uint32_t) && addr + sizeof(Edge) <= prev->second;
    }

    bool is_live_host_target_locked(uintptr_t addr) const {
        auto it = live_host_blocks.upper_bound(addr);
        if (it == live_host_blocks.begin()) return false;
        const auto prev = std::prev(it);
        return addr >= prev->first && addr < prev->second;
    }

    // Lock-free probe of the shared branch index. Caller must hold a Running guard.
    Block* find_published(uintptr_t pc) noexcept {
        for (Block* b = bucket(pc).load(std::memory_order_acquire);
             b;
             b = b->next.load(std::memory_order_acquire)) {
            if (b->pc == pc) return b;
        }
        return nullptr;
    }

    uint32_t* lookup(uintptr_t pc, ReaderSlot& slot, std::string& error) {
        if (Block* hit = find_published(pc)) {
            slot.hits.fetch_add(1, std::memory_order_relaxed);
            ensure_icache_sync(slot);
            return hit->entry;
        }
        if (!slot.decoder) slot.decoder = std::make_unique<Decoder>();
        std::shared_lock pin(ranges_mu);
        const auto bytes = available(pc);
        if ((pc & 3) || bytes < 4) {
            char addr[64];
            std::snprintf(addr, sizeof(addr), "0x%llx", uint64_t(pc));
            error = std::string("AArch64 branch target outside registered executable guest segments: ") + addr;
            return nullptr;
        }
        auto& scratch = slot.scratch;
        scratch.clear();
        const bool trace_startup = startup::enabled();
        const auto begin = trace_startup ? clock_gettime_nsec_np(CLOCK_MONOTONIC) : 0;
        size_t guest_bytes = 0;
        if (!slot.decoder->translate(pc, bytes, scratch, error, uintptr_t(targets), &guest_bytes,
                                     g_thread_slot)) return nullptr;
        const auto decoded = trace_startup ? clock_gettime_nsec_np(CLOCK_MONOTONIC) : 0;
        uint32_t* entry = nullptr;
        {
            std::lock_guard lock(mu);
            if (pending.load(std::memory_order_relaxed)) collect_locked();
            // Another reader may have won the race. Publish at most once,
            // including the arena allocation and instruction-cache flush.
            if (Block* hit = find_published(pc)) {
                slot.hits.fetch_add(1, std::memory_order_relaxed);
                entry = hit->entry;
            } else {
                // Keep publication timing comparable with serialized lookup.
                // Time spent waiting to enter the writer is not arena work.
                const auto publishing = trace_startup ? clock_gettime_nsec_np(CLOCK_MONOTONIC) : 0;
                entry = arena.publish(scratch, error);
                if (!entry) return nullptr;
                const size_t host_bytes = scratch.size() * sizeof(uint32_t);
                auto& head = bucket(pc);
                auto& node = blocks[pc];
                node.reset(new Block{pc, entry, head.load(std::memory_order_relaxed),
                                     host_bytes, guest_bytes});
                max_block_guest_bytes = std::max(max_block_guest_bytes, guest_bytes);
                const auto host_start = reinterpret_cast<uintptr_t>(entry);
                live_host_blocks[host_start] = host_start + host_bytes;
                // Publish new instruction generation before exposing the block to readers.
                code_gen.fetch_add(1, std::memory_order_release);
                head.store(node.get(), std::memory_order_release);
                if (trace_startup) {
                    startup::record_block(pc, decoded - begin, clock_gettime_nsec_np(CLOCK_MONOTONIC) - publishing);
                }
                static const bool trace = std::getenv("ARTLET_TRACE_BLOCKS") != nullptr;
                if (trace) std::fprintf(stderr, "[block] %p %llx %zu\n", static_cast<void*>(entry), uint64_t(pc), scratch.size());
            }
        }
        if (entry) ensure_icache_sync(slot);
        return entry;
    }

    uint64_t syscall(uint64_t nr, const uint64_t* args) {
        ReaderSlot* slot = (tl_active_slot && tl_active_engine_id == engine_id)
                               ? tl_active_slot
                               : try_cached_slot();
        if (slot) {
            slot->syscalls.fetch_add(1, std::memory_order_relaxed);
        } else {
            std::lock_guard slock(slot_mu);
            ++folded_syscalls;
        }
        if (auto result = bionic_system::dispatch(nr, args, true)) return uint64_t(*result);
        if (args) {
            if (auto io_res = io_syscall(nr, args)) return static_cast<uint64_t>(*io_res);
            if (auto net_res = net_syscall(nr, args)) return static_cast<uint64_t>(*net_res);
        }
        switch (nr) {
            case 93: // __NR_exit
                pthread_exit(reinterpret_cast<void*>(static_cast<uintptr_t>(args ? args[0] : 0)));
            case 94: // __NR_exit_group
                _exit(args ? static_cast<int>(args[0]) : 0);
            case 96: { // __NR_set_tid_address
                uint64_t tid = 0;
                return pthread_threadid_np(nullptr, &tid) == 0 ? tid : uint64_t(-5);
            }
            case 98: // __NR_futex
                if (!args) return uint64_t(-EFAULT);
                return static_cast<uint64_t>(futex(args));
            case 99: // __NR_set_robust_list
                if (!args) return uint64_t(-EFAULT);
                return args[1] == 24 ? 0 : uint64_t(-EINVAL);
            case 101: { // __NR_nanosleep
                if (!args || !args[0]) return uint64_t(-EFAULT);
                const auto* req = reinterpret_cast<const timespec*>(args[0]);
                auto* rem = reinterpret_cast<timespec*>(args[1]);
                const int rc = nanosleep(req, rem);
                return rc < 0 ? uint64_t(-darwin_to_linux_errno(errno)) : 0;
            }
            case 113: case 114: { // __NR_clock_gettime / __NR_clock_getres
                if (!args) return uint64_t(-EFAULT);
                const auto id = host_clock(static_cast<int>(args[0]));
                if (!id) return uint64_t(-EINVAL);
                auto* ts = reinterpret_cast<timespec*>(args[1]);
                if (nr == 113 && !ts) return uint64_t(-EFAULT);
                timespec ignored{};
                const int rc = nr == 113 ? clock_gettime(*id, ts) : clock_getres(*id, ts ? ts : &ignored);
                return rc < 0 ? uint64_t(-darwin_to_linux_errno(errno)) : 0;
            }
            case 115: { // __NR_clock_nanosleep
                if (!args || !args[2]) return uint64_t(-EFAULT);
                clockid_t id = CLOCK_REALTIME;
                switch (static_cast<int>(args[0])) {
                    case 0: break;
                    case 1: case 7: id = CLOCK_MONOTONIC; break;
                    default: return uint64_t(-EINVAL);
                }
                const int flags = static_cast<int>(args[1]);
                if (flags & ~1) return uint64_t(-EINVAL);
                const auto* req = reinterpret_cast<const timespec*>(args[2]);
                auto* rem = reinterpret_cast<timespec*>(args[3]);
                if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
                    return uint64_t(-EINVAL);
                }
                timespec rel = *req;
                if (flags & 1) {  // TIMER_ABSTIME
                    timespec now{};
                    clock_gettime(id, &now);
                    if (req->tv_sec < now.tv_sec ||
                        (req->tv_sec == now.tv_sec && req->tv_nsec <= now.tv_nsec)) {
                        return 0;
                    }
                    rel.tv_sec = req->tv_sec - now.tv_sec;
                    rel.tv_nsec = req->tv_nsec - now.tv_nsec;
                    if (rel.tv_nsec < 0) {
                        --rel.tv_sec;
                        rel.tv_nsec += 1000000000L;
                    }
                }
                const int rc = nanosleep(&rel, (flags & 1) ? nullptr : rem);
                return rc < 0 ? uint64_t(-darwin_to_linux_errno(errno)) : 0;
            }
            case 130: case 131: { // __NR_tkill / __NR_tgkill
                if (!args) return uint64_t(-EFAULT);
                const unsigned sig = static_cast<unsigned>(nr == 130 ? args[1] : args[2]);
                if (sig == 0) return 0;
                const uint64_t tid = nr == 130 ? args[0] : args[1];
                uint64_t self_tid = 0;
                pthread_threadid_np(nullptr, &self_tid);
                if (tid == self_tid) {
                    const int rc = Arm64Signals::send(reinterpret_cast<uintptr_t>(pthread_self()), sig);
                    return rc == 0 ? 0 : uint64_t(-darwin_to_linux_errno(rc));
                }
                return uint64_t(-ESRCH);
            }
            case 132: { // __NR_sigaltstack
                if (!args) return uint64_t(-EFAULT);
                const int rc = arm64_sigaltstack(
                    reinterpret_cast<const Arm64AltStack*>(args[0]),
                    reinterpret_cast<Arm64AltStack*>(args[1]));
                return rc == 0 ? 0 : uint64_t(-darwin_to_linux_errno(rc));
            }
            case 134: { // __NR_rt_sigaction (Linux kernel sigaction layout differs from Bionic sigaction64)
                if (!args || static_cast<size_t>(args[3]) != sizeof(uint64_t)) return uint64_t(-EINVAL);
                struct KernelSigaction {
                    uint64_t handler, flags, restorer, mask;
                };
                Arm64Action in{}, out{};
                const Arm64Action* in_ptr = nullptr;
                if (auto* k_in = reinterpret_cast<const KernelSigaction*>(args[1])) {
                    in = {k_in->flags, k_in->handler, k_in->mask, k_in->restorer};
                    in_ptr = &in;
                }
                auto* k_out = reinterpret_cast<KernelSigaction*>(args[2]);
                const int rc = arm64_sigaction(static_cast<unsigned>(args[0]), in_ptr, k_out ? &out : nullptr);
                if (rc != 0) return uint64_t(-darwin_to_linux_errno(rc));
                if (k_out) *k_out = {out.handler, out.flags, out.restorer, out.mask};
                return 0;
            }
            case 135: { // __NR_rt_sigprocmask
                if (!args || static_cast<size_t>(args[3]) != sizeof(uint64_t)) return uint64_t(-EINVAL);
                const int rc = Arm64Signals::current().change_mask(
                    static_cast<int>(args[0]),
                    reinterpret_cast<const uint64_t*>(args[1]),
                    reinterpret_cast<uint64_t*>(args[2]));
                return rc == 0 ? 0 : uint64_t(-darwin_to_linux_errno(rc));
            }
            case 136: { // __NR_rt_sigpending
                if (!args || static_cast<size_t>(args[1]) != sizeof(uint64_t)) return uint64_t(-EINVAL);
                if (!args[0]) return uint64_t(-EFAULT);
                *reinterpret_cast<uint64_t*>(args[0]) = Arm64Signals::current().pending_signals();
                return 0;
            }
            case 166: // __NR_umask
                if (!args) return uint64_t(-EFAULT);
                return static_cast<uint64_t>(::umask(static_cast<mode_t>(args[0])));
            case 169: { // __NR_gettimeofday (Linux AArch64 timeval uses 64-bit tv_usec)
                if (!args) return uint64_t(-EFAULT);
                timeval tv{};
                struct timezone tz{};
                const int rc = gettimeofday(args[0] ? &tv : nullptr, args[1] ? &tz : nullptr);
                if (rc < 0) return uint64_t(-darwin_to_linux_errno(errno));
                if (args[0]) {
                    auto* out = reinterpret_cast<int64_t*>(args[0]);
                    out[0] = static_cast<int64_t>(tv.tv_sec);
                    out[1] = static_cast<int64_t>(tv.tv_usec);
                }
                if (args[1]) {
                    std::memcpy(reinterpret_cast<void*>(args[1]), &tz, sizeof(tz));
                }
                return 0;
            }
            case 172: return getpid(); // __NR_getpid
            case 174: case 175: case 176: case 177: // __NR_getuid/geteuid/getgid/getegid
                return rewriter_logical_uid();
            case 178: {
                uint64_t tid = 0;
                return pthread_threadid_np(nullptr, &tid) == 0 ? tid : uint64_t(-5);
            }
            case 214: // __NR_brk (never disturb host allocator break)
                return uint64_t(-ENOMEM);
            case 220:  // __NR_clone
                return uint64_t(-process::clone_error(args ? args[0] : 0));
            case 221:  // __NR_execve
            case 281:  // __NR_execveat
                return uint64_t(-EPERM);
            case 435:  // __NR_clone3
                return uint64_t(-38);
            case 215: case 222: case 226: case 227: case 228: case 229: case 232: case 233:
                // munmap / mmap / mprotect / msync / mlock / munlock / mincore / madvise
                if (!args) return uint64_t(-EFAULT);
                return static_cast<uint64_t>(vm_syscall(owner, nr, args));
            case 278: { // __NR_getrandom
                if (!args || (args[2] & ~7ULL)) return uint64_t(-EINVAL);
                if (!args[0] && args[1]) return uint64_t(-EFAULT);
                size_t n = std::min<uint64_t>(args[1], 0x1ffffff);
                if (n) arc4random_buf(reinterpret_cast<void*>(args[0]), n);
                return n;
            }
            default:
                if (slot) {
                    slot->unsupported_syscalls.fetch_add(1, std::memory_order_relaxed);
                } else {
                    std::lock_guard slock(slot_mu);
                    ++folded_unsupported_syscalls;
                }
                artlet::guest::compat::missing_syscall(nr);
                return uint64_t(-38); // Linux -ENOSYS. Never issue a Darwin syscall by number.
        }
    }

    void* resolve(Registers& regs, const Edge* edge, std::string& error) {
        // Capture unlink generation before reading the edge so optional direct-branch
        // linking can reject stale edges after a concurrent remove_code().
        const uint64_t unlink_before = unlink_gen.load(std::memory_order_acquire);
        // Copy all metadata before any JIT write-protection toggle.
        Edge metadata;
        std::memcpy(&metadata, edge, sizeof(metadata));
        const auto [pc, kind, op] = metadata;
        uintptr_t target = pc + 4;
        auto& inv = *current;
        switch (kind) {
            case Exit::Borrow:
                inv.thread.saved = regs.x[op];
                regs.x[op] = inv.thread.x18;
                return reinterpret_cast<uint8_t*>(const_cast<Edge*>(edge) + 1) + sizeof(uintptr_t);
            case Exit::Release:
                inv.thread.x18 = regs.x[op];
                regs.x[op] = inv.thread.saved;
                break;
            case Exit::Address:
                std::memcpy(&inv.thread.x18, reinterpret_cast<const uint8_t*>(edge + 1) + sizeof(uintptr_t), 8);
                break;
            case Exit::Test: {
                const bool bit = (op & 0x7e000000) == 0x36000000;
                const unsigned shift = ((op >> 26) & 32) | ((op >> 19) & 31);
                const auto value = bit ? ((inv.thread.x18 >> shift) & 1) :
                                   (op >> 31 ? inv.thread.x18 : uint32_t(inv.thread.x18));
                const unsigned bits = bit ? 14 : 19;
                if ((value != 0) == bool(op & (1u << 24))) {
                    const auto delta = int32_t(op << (27 - bits)) >> (32 - bits);
                    target = pc + intptr_t(delta) * 4;
                }
                break;
            }
            case Exit::Direct:
                target = pc;
                break;
            case Exit::Branch:
            case Exit::Call:
                target = ((op >> 5) & 31) == 18 ? inv.thread.x18 : regs.x[(op >> 5) & 31];
                if (kind == Exit::Call) regs.x[30] = pc + 4;
                break;
            case Exit::Syscall:
                inv.interrupted = &regs;
                inv.guest_pc = pc;
                regs.x[0] = syscall(regs.x[8], regs.x);
                inv.interrupted = nullptr;
                break;
            case Exit::ThreadPointer:
                if ((op & 31) != 31) {
                    const uintptr_t tp = Rewriter::thread_pointer();
                    if ((op & 31) == 18) inv.thread.x18 = tp;
                    else regs.x[op & 31] = tp;
                }
                break;
            case Exit::IcacheInvalidate: {
                const unsigned rt = op & 31;
                const uintptr_t va = (rt == 31) ? 0 : (rt == 18 ? inv.thread.x18 : regs.x[rt]);
                // Strip AArch64 TBI top byte and invalidate the 64-byte CTR_EL0.IminLine cache line.
                const uintptr_t line = translate::strip_a64_tbi(va) & ~uintptr_t(63);
                if (line <= UINTPTR_MAX - 64) {
                    std::lock_guard pin(ranges_mu);
                    std::lock_guard lock(mu);
                    retire_blocks_locked(line, line + 64);
                }
                break;
            }
        }
        if (const Import* fn = imports.find(target)) {
            inv.interrupted = &regs;
            inv.guest_pc = regs.x[30];
            Arm64Signals::current().poll();
            const bool ok = (*fn)(regs, error);
            inv.interrupted = nullptr;
            if (!ok) return nullptr;
            target = regs.x[30];
        } else if (kind == Exit::Branch || kind == Exit::Call) {
            inv.interrupted = &regs;
            inv.guest_pc = target;
            Arm64Signals::current().poll();
            inv.interrupted = nullptr;
        }
        if (target == kReturn) return nullptr;
        ReaderSlot* slot = (tl_active_slot && tl_active_engine_id == engine_id)
                               ? tl_active_slot
                               : try_cached_slot();
        // Quiescent boundary: Exit::Borrow already returned and no host block pointer is live.
        // Hand off our reader epoch only when this slot actually pins a pending retired batch
        // (slot->epoch <= max_pending_cutoff) so sleeping threads never cause active threads
        // to thrash mu or disable direct branch linking.
        bool epoch_refreshed = false;
        if (slot && slot->epoch.load(std::memory_order_relaxed) <=
                        max_pending_cutoff.load(std::memory_order_acquire)) {
            if (const uint64_t old_epoch = refresh_reader_epoch(*slot); old_epoch != 0) {
                epoch_refreshed = true;
                if (old_epoch <= max_pending_cutoff.load(std::memory_order_seq_cst)) {
                    if (std::unique_lock lock(mu, std::try_to_lock); lock.owns_lock()) {
                        collect_locked();
                    }
                }
            }
        }
        auto* entry = lookup(target, *slot, error);
        if (!entry && !error.empty()) {
            char context[96];
            std::snprintf(context, sizeof(context), " (from %#llx, lr=%#llx, op=%#x)",
                          static_cast<unsigned long long>(pc),
                          static_cast<unsigned long long>(regs.x[30]), op);
            error += context;
        }
        if (entry && !epoch_refreshed && kind == Exit::Direct && pc == target &&
            unlink_gen.load(std::memory_order_acquire) == unlink_before) {
            auto* patch_slot = reinterpret_cast<uint32_t*>(const_cast<Edge*>(edge)) - 5;
            if (std::atomic_ref<uint32_t>(*patch_slot).load(std::memory_order_relaxed) == 0x14000001u) {
                if (std::unique_lock link_lock(mu, std::try_to_lock); link_lock.owns_lock()) {
                    if (unlink_gen.load(std::memory_order_relaxed) == unlink_before &&
                        is_live_host_edge_locked(edge)) {
                        auto bit = blocks.find(target);
                        if (bit != blocks.end() && bit->second->entry == entry &&
                            arena.link(edge, entry + 1)) {
                            ++counters.linked;
                        }
                    }
                }
            }
        }
        return entry;
    }

    void retire_stub_locked(uint32_t* stub, size_t bytes) {
        const uint64_t cutoff = global_epoch.fetch_add(1, std::memory_order_seq_cst);
        retired_batches.push_back(RetiredBatch{cutoff, {}, {RetiredStub{stub, bytes}}, {}, {}});
        update_pending_locked();
    }

    void sync_active_icache() {
        if (ReaderSlot* slot = (tl_active_slot && tl_active_engine_id == engine_id)
                                   ? tl_active_slot
                                   : try_cached_slot()) {
            ensure_icache_sync(*slot);
        }
    }

    uint32_t* unaligned_resume(uint32_t* entry, unsigned pad, std::string& error) {
        if (!entry || pad == 0 || pad >= 16 || entry[0] != 0xa8c947f0u) return entry;
        uint32_t* const body = entry + 1;
        const UnalignedStubKey key{reinterpret_cast<uintptr_t>(body), static_cast<uint8_t>(pad), 0};
        uint32_t* stub = nullptr;
        {
            std::lock_guard lock(mu);
            if (pending.load(std::memory_order_relaxed)) collect_locked();
            if (auto it = unaligned_stubs.find(key); it != unaligned_stubs.end()) {
                stub = it->second.stub;
            } else {
                stub = arena.publish_unaligned_stub(body, pad, error);
                if (stub) {
                    code_gen.fetch_add(1, std::memory_order_release);
                    if (is_live_host_target_locked(reinterpret_cast<uintptr_t>(body))) {
                        unaligned_stubs.emplace(key, UnalignedStubEntry{stub, 16, nullptr});
                    } else {
                        // Target block was already retired for this pinned reader; do not cache.
                        retire_stub_locked(stub, 16);
                    }
                }
            }
        }
        if (stub) sync_active_icache();
        return stub;
    }

    uint32_t* unaligned_literal_resume(uintptr_t kpush_pc, unsigned pad, std::string& error) {
        if (!kpush_pc || pad == 0 || pad >= 16) return nullptr;
        const uintptr_t base = arena.base();
        if (!base || kpush_pc < base || kpush_pc >= base + kCapacity) return nullptr;
        const auto* code = reinterpret_cast<const uint32_t*>(kpush_pc);
        size_t load_words = 0;
        if (!match_spilled_literal_load(code, (base + kCapacity - kpush_pc) / 4, load_words)) {
            return nullptr;
        }
        const UnalignedStubKey key{kpush_pc, static_cast<uint8_t>(pad), 1};
        uint32_t* stub = nullptr;
        {
            std::lock_guard lock(mu);
            if (pending.load(std::memory_order_relaxed)) collect_locked();
            if (auto it = unaligned_stubs.find(key); it != unaligned_stubs.end()) {
                stub = it->second.stub;
            } else {
                stub = arena.publish_unaligned_literal_stub(code, load_words, pad, error);
                if (stub) {
                    code_gen.fetch_add(1, std::memory_order_release);
                    if (is_live_host_target_locked(kpush_pc)) {
                        unaligned_stubs.emplace(key, UnalignedStubEntry{stub, 32, nullptr});
                    } else {
                        retire_stub_locked(stub, 32);
                    }
                }
            }
        }
        if (stub) sync_active_icache();
        return stub;
    }

    void unlink_unaligned_return(const Edge* edge) {
        std::lock_guard lock(mu);
        if (linked_ret_edges.find(edge) == linked_ret_edges.end()) return;
        active_ret_edge_stub.erase(edge);
        if (is_live_host_edge_locked(edge)) {
            arena.relink(edge, nullptr);
            code_gen.fetch_add(1, std::memory_order_release);
        }
    }

    void maybe_link_unaligned_return(const Edge* edge, const Edge& metadata, uint64_t unlink_before,
                                     uint64_t cached_lr, uint32_t* resume_stub,
                                     uint32_t* target_entry, unsigned pad) {
        // Only RET x30 (with fast return-table slot) benefits from signal-free return linking.
        if (metadata.kind != Exit::Branch || metadata.insn != 0xd65f03c0u) return;
        if (imports.find(cached_lr) != nullptr) return;
        if (unlink_gen.load(std::memory_order_acquire) != unlink_before) return;
        bool need_icache_sync = false;
        {
            std::lock_guard lock(mu);
            if (unlink_gen.load(std::memory_order_relaxed) != unlink_before) return;
            auto bit = blocks.find(cached_lr);
            if (bit == blocks.end() || bit->second->entry != target_entry ||
                !is_live_host_edge_locked(edge)) {
                return;
            }
            const UnalignedStubKey skey{reinterpret_cast<uintptr_t>(target_entry + 1),
                                        static_cast<uint8_t>(pad), 0};
            auto sit = unaligned_stubs.find(skey);
            if (sit == unaligned_stubs.end() || sit->second.stub != resume_stub) {
                return;
            }
            if (!sit->second.ret_target) {
                sit->second.ret_target = std::make_unique<RetTarget>(RetTarget{cached_lr, resume_stub});
            }
            const RetTarget* target_desc = sit->second.ret_target.get();

            const UnalignedRetKey rkey{edge, static_cast<uint8_t>(pad)};
            uint32_t* ret_stub = nullptr;
            if (auto it = unaligned_ret_stubs.find(rkey); it != unaligned_ret_stubs.end()) {
                it->second.slot->store(target_desc, std::memory_order_release);
                ret_stub = it->second.stub;
            } else {
                auto slot = std::make_unique<std::atomic<const RetTarget*>>(target_desc);
                std::string ignore_err;
                ret_stub = arena.publish_unaligned_ret_stub(edge, slot.get(), pad, ignore_err);
                if (!ret_stub) return;
                unaligned_ret_stubs.emplace(rkey, UnalignedRetEntry{ret_stub, std::move(slot)});
                need_icache_sync = true;
            }
            auto& active = active_ret_edge_stub[edge];
            if (active != ret_stub) {
                if (linked_ret_edges.find(edge) == linked_ret_edges.end()) {
                    if (!arena.link(edge, ret_stub)) return;
                    linked_ret_edges.insert(edge);
                } else {
                    if (!arena.relink(edge, ret_stub)) return;
                }
                active = ret_stub;
                need_icache_sync = true;
            }
            if (need_icache_sync) code_gen.fetch_add(1, std::memory_order_release);
        }
        if (need_icache_sync) sync_active_icache();
    }

    void retire_blocks_locked(uintptr_t start, uintptr_t end) {
        std::vector<std::unique_ptr<Block>> removed;
        const uintptr_t search_start =
            (start > max_block_guest_bytes) ? (start - max_block_guest_bytes) : 0;
        for (auto bit = blocks.lower_bound(search_start); bit != blocks.end() && bit->first < end;) {
            const uintptr_t pc = bit->first;
            const size_t len = bit->second->guest_bytes;
            if (pc < start && start - pc >= len) {
                ++bit;
                continue;
            }
            auto* link = &bucket(pc);
            auto& node = bit->second;
            while (link->load(std::memory_order_relaxed) != node.get()) {
                link = &link->load(std::memory_order_relaxed)->next;
            }
            link->store(node->next.load(std::memory_order_relaxed), std::memory_order_release);
            live_host_blocks.erase(reinterpret_cast<uintptr_t>(node->entry));
            removed.push_back(std::move(node));
            bit = blocks.erase(bit);
        }
        std::vector<RetiredStub> removed_stubs;
        std::vector<std::unique_ptr<RetTarget>> removed_ret_targets;
        std::vector<std::unique_ptr<std::atomic<const RetTarget*>>> removed_ret_slots;
        if (!removed.empty() && !unaligned_stubs.empty()) {
            for (auto sit = unaligned_stubs.begin(); sit != unaligned_stubs.end();) {
                if (!is_live_host_target_locked(sit->first.target_body)) {
                    removed_stubs.push_back(RetiredStub{sit->second.stub, sit->second.bytes});
                    if (sit->second.ret_target) {
                        removed_ret_targets.push_back(std::move(sit->second.ret_target));
                    }
                    sit = unaligned_stubs.erase(sit);
                } else {
                    ++sit;
                }
            }
        }
        if (!removed.empty()) {
            arena.unlink();
            for (auto& [rkey, rentry] : unaligned_ret_stubs) {
                removed_stubs.push_back(RetiredStub{rentry.stub, 64});
                if (rentry.slot) removed_ret_slots.push_back(std::move(rentry.slot));
            }
            unaligned_ret_stubs.clear();
            active_ret_edge_stub.clear();
            linked_ret_edges.clear();
            unlink_gen.fetch_add(1, std::memory_order_release);
            code_gen.fetch_add(1, std::memory_order_release);
            const uint64_t cutoff = global_epoch.fetch_add(1, std::memory_order_seq_cst);
            retired_batches.push_back(
                RetiredBatch{cutoff, std::move(removed), std::move(removed_stubs),
                             std::move(removed_ret_targets), std::move(removed_ret_slots)});
            update_pending_locked();
            collect_locked();
        }
    }
};

extern "C" void* artlet_a64_resolve(Registers* regs, const Edge* edge) {
    auto& inv = *current;
    regs->host_sp = inv.host_sp;
    const uint64_t trap_sp = inv.trap.guest_sp;
    const uint32_t trap_kind = inv.trap.kind;
    inv.trap.guest_sp = 0;
    inv.trap.kind = UnalignedTrap::kNone;
    if (trap_kind == UnalignedTrap::kLiteral) {
        return inv.engine.unaligned_literal_resume(
            reinterpret_cast<uintptr_t>(edge), static_cast<unsigned>(trap_sp & 15u), inv.error);
    }
    if (trap_sp) {
        regs->guest_sp_pad = trap_sp & 15u;
    }
    const unsigned entry_pad = static_cast<unsigned>(regs->guest_sp_pad);
    if (trap_kind == UnalignedTrap::kRetMismatch && entry_pad == 0) {
        inv.engine.unlink_unaligned_return(edge);
    }
    // Snapshot edge metadata and unlink generation while our reader epoch pins `edge`.
    Edge entry_meta;
    std::memcpy(&entry_meta, edge, sizeof(entry_meta));
    const uint64_t entry_unlink = inv.engine.unlink_gen.load(std::memory_order_acquire);
    void* target = inv.engine.resolve(*regs, edge, inv.error);
    if (!target) return nullptr;
    const unsigned resume_pad = static_cast<unsigned>(
        regs->resume_sp ? (regs->resume_sp & 15u) : entry_pad);
    if (!resume_pad) return target;
    if (regs->resume_sp) regs->resume_sp &= ~uint64_t(15);
    auto* target_entry = reinterpret_cast<uint32_t*>(target);
    uint32_t* stub = inv.engine.unaligned_resume(target_entry, resume_pad, inv.error);
    if (stub && stub != target_entry && !regs->resume_sp) {
        inv.engine.maybe_link_unaligned_return(
            edge, entry_meta, entry_unlink, regs->x[30], stub, target_entry, resume_pad);
    }
    return stub;
}

void Rewriter::set_art_sigchain_add(void* fn) {
    g_art_sigchain_add.store(reinterpret_cast<AddSpecialSignalHandlerFnPtr>(fn),
                             std::memory_order_release);
}

Rewriter::Rewriter() : impl_(std::make_unique<Impl>(*this)) {
    init_signal_invocation_key();
}
Rewriter::~Rewriter() = default;

uintptr_t Rewriter::thread_pointer() {
    if (!slots_initialized) {
        uint64_t tid = 0;
        pthread_threadid_np(nullptr, &tid);
        guest_thread.tid = static_cast<int32_t>(tid);
        guest_thread.cached_pid = static_cast<uint32_t>(getpid());
        slots[8] = reinterpret_cast<uintptr_t>(&slots[8]);       // TLS_SLOT_SELF (TPIDR_EL0 + 0)
        slots[9] = reinterpret_cast<uintptr_t>(&guest_thread);   // TLS_SLOT_THREAD_ID (TPIDR_EL0 + 8)
        arc4random_buf(&slots[13], sizeof(slots[13]));           // TLS_SLOT_STACK_GUARD (TPIDR_EL0 + 40)
        slots_initialized = true;
    }
    return reinterpret_cast<uintptr_t>(&slots[8]);
}

bool Rewriter::add_code(std::span<const std::byte> code, std::string& error) {
    return add_code_batch({&code, 1}, error);
}

bool Rewriter::add_code_batch(std::span<const std::span<const std::byte>> code, std::string& error) {
    std::lock_guard lock(impl_->ranges_mu);
    for (size_t i = 0; i < code.size(); ++i) {
        const auto start = reinterpret_cast<uintptr_t>(code[i].data());
        const auto end = start + code[i].size();
        auto next = impl_->ranges.lower_bound(start);
        if (!start || start >= end || (start & 3) || code[i].size() < 4 ||
            (next != impl_->ranges.end() && end > next->first) ||
            (next != impl_->ranges.begin() && std::prev(next)->second > start)) {
            // No other thread can observe or translate these unpublished ranges.
            for (const auto& previous : code.first(i))
                impl_->ranges.erase(reinterpret_cast<uintptr_t>(previous.data()));
            error = "invalid or overlapping AArch64 code range";
            return false;
        }
        impl_->ranges.emplace_hint(next, start, end);
    }
    return true;
}

void Rewriter::remove_code(uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    std::lock_guard pin(impl_->ranges_mu);
    std::lock_guard lock(impl_->mu);
    auto& ranges = impl_->ranges;
    auto it = ranges.lower_bound(start);
    if (it != ranges.begin() && std::prev(it)->second > start) {
        --it;
    }
    while (it != ranges.end() && it->first < end) {
        const uintptr_t r_start = it->first;
        const uintptr_t r_end = it->second;
        it = ranges.erase(it);
        if (r_start < start) {
            ranges.emplace_hint(it, r_start, start);
        }
        if (r_end > end) {
            it = ranges.emplace_hint(it, end, r_end);
            break;
        }
    }
    impl_->retire_blocks_locked(start, end);
}

void Rewriter::invalidate_code(uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    std::lock_guard pin(impl_->ranges_mu);
    std::lock_guard lock(impl_->mu);
    impl_->retire_blocks_locked(start, end);
}

bool Rewriter::contains(uintptr_t pc) const {
    std::shared_lock lock(impl_->ranges_mu);
    return impl_->available(pc) >= 4;
}

bool Rewriter::is_import(uintptr_t pc) const {
    return impl_->imports.find(pc) != nullptr;
}

uintptr_t Rewriter::add_import(Import fn) {
    return impl_->imports.add(std::move(fn));
}

bool Rewriter::invoke(uintptr_t pc, const Arguments& args, Result* result, std::string& error) {
    error.clear();
    // DEX method parameters occupy at most 255 words. Bound the dynamic
    // allocation in the entry gateway, including for non-JNI callers.
    if (args.slots > 255 || (args.slots && !args.stack)) {
        error = "invalid AArch64 argument frame";
        return false;
    }
    // A TLS destructor or other callback can itself be an imported
    // function pointer. Import tokens have no corresponding ELF code.
    if (const Import* fn = impl_->imports.find(pc)) {
        struct DirectFrame {
            Registers regs{};
            uint64_t spill[Registers::kExitFrameBytes / sizeof(uint64_t)]{};
            uint64_t stack[255]{};
        };
        static_assert(offsetof(DirectFrame, stack) ==
                      sizeof(Registers) + Registers::kExitFrameBytes);
        DirectFrame frame;
        std::memcpy(frame.regs.x, args.x, sizeof(args.x));
        if (args.slots) std::memcpy(frame.stack, args.stack, args.slots * sizeof(uint64_t));
        for (unsigned i = 0; i < 8; ++i)
            std::memcpy(frame.regs.q[i], &args.d[i], sizeof(uint64_t));
        if (!(*fn)(frame.regs, error)) return false;
        if (result) {
            result->x0 = frame.regs.x[0];
            std::memcpy(&result->d0, frame.regs.q[0], sizeof(uint64_t));
        }
        return true;
    }
    Impl::Running running(*impl_);
    uint32_t* entry = impl_->lookup(pc, *running.slot, error);
    if (!entry) return false;
    Arm64Signals::current().attach(this, [](void* ctx, uintptr_t handler, unsigned sig,
                                            const void* info, uint64_t mask) {
        Arm64SignalContext interrupted{};
        if (info && current && current->interrupted) {
            const auto& r = *current->interrupted;
            interrupted.capture(mask, r.x, r.guest_sp(), current->guest_pc, r.nzcv, r.q, r.fpsr, r.fpcr);
            interrupted.x[18] = current->thread.x18;
        }
        Arguments a;
        a.x[0] = sig;
        a.x[1] = uintptr_t(info);
        a.x[2] = info ? uintptr_t(&interrupted) : 0;
        std::string why;
        if (!static_cast<Rewriter*>(ctx)->invoke(handler,a,nullptr,why))
            std::fprintf(stderr, "[signal] %s\n",why.c_str());
    }, signal_hint());
    Invocation inv{*impl_, error, 0, impl_->arena.base()};
    if (!set_signal_invocation(&inv, error)) return false;
    auto* previous = current;
    current = &inv;
    Result value = artlet_a64_enter(&args, entry + 1, &inv.host_sp, kReturn);
    current = previous;
    restore_signal_invocation(previous);
    if (result) *result = value;
    return error.empty();
}

void* Rewriter::make_entry(void* binding, NativeCall call, std::string& error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->pending.load(std::memory_order_relaxed)) impl_->collect_locked();
    Code code;
    constant(code, 16, reinterpret_cast<uintptr_t>(binding));
    constant(code, 15, reinterpret_cast<uintptr_t>(call));
    constant(code, 17, reinterpret_cast<uintptr_t>(&artlet_a64_native));
    code.push_back(0xd61f0220); // br x17
    void* entry = impl_->arena.publish(code, error);
    if (entry) impl_->code_gen.fetch_add(1, std::memory_order_release);
    return entry;
}

int64_t Rewriter::linux_syscall(uint64_t nr, const uint64_t* args) {
    return int64_t(impl_->syscall(nr, args));
}

void* Rewriter::callback(uintptr_t pc, std::string& error, bool persistent) {
    if (!pc) return nullptr;
    if (!contains(pc)) {
        error = "callback outside guest code";
        return nullptr;
    }
    if (persistent) dl::pin_address(pc);
    std::lock_guard lock(impl_->callback_mu);
    auto& cb = impl_->callbacks[pc];
    if (!cb.entry) {
        cb = {this, pc, nullptr};
        cb.entry = make_entry(&cb, [](void* ctx, const Arguments& in, const uint8_t*) {
            auto& callback = *static_cast<Impl::Callback*>(ctx);
            Arguments args;
            std::memcpy(args.x, in.x, sizeof(in.x));
            std::memcpy(args.d, in.d, sizeof(in.d));
            std::string why;
            Result value{};
            if (!callback.engine->invoke(callback.pc, args, &value, why)) {
                std::fprintf(stderr, "[Rewriter] callback %llx: %s\n", uint64_t(callback.pc), why.c_str());
                return Result{};
            }
            return value;
        }, error);
    }
    return cb.entry;
}

Statistics Rewriter::stats() const {
    std::lock_guard lock(impl_->mu);
    auto ret = impl_->counters;
    ret.blocks = impl_->blocks.size();
    ret.used_bytes = impl_->arena.used;
    std::lock_guard slock(impl_->slot_mu);
    (void)impl_->reap_and_min_epoch_locked();
    ret.hits = impl_->folded_hits;
    ret.syscalls = impl_->folded_syscalls;
    ret.unsupported_syscalls = impl_->folded_unsupported_syscalls;
    for (const auto& s : impl_->reader_slots) {
        ret.hits += s->hits.load(std::memory_order_relaxed);
        ret.syscalls += s->syscalls.load(std::memory_order_relaxed);
        ret.unsupported_syscalls += s->unsupported_syscalls.load(std::memory_order_relaxed);
    }
    return ret;
}
} // namespace artlet::guest::a64
