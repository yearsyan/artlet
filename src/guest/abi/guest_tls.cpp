#include "guest/abi/guest_tls.hpp"
#include "guest/libdl.hpp"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace artlet::guest {

namespace {

struct ThreadAtExitEntry {
    uintptr_t pc, obj;
    GuestTlsRegistry::InvokeDtor invoke;
    dl::Lease lease;
};

struct ThreadTlsState {
    uint64_t epoch = 0;
    std::unordered_map<uint64_t, void*> blocks;
    // LIFO destructor list registered via __cxa_thread_atexit_impl.
    std::vector<ThreadAtExitEntry> dtors;
};

std::mutex g_tls_desc_mu;
uint64_t next_tls_id = 1;
std::unordered_map<uint64_t, GuestTlsDescriptor> g_tls_descs;
std::atomic<uint64_t> tls_epoch{0};
pthread_key_t g_tls_key{};
std::once_flag g_tls_key_once;

// Early-reserved low-index (<32) glibc pthread_key_t for unmodified Android Go c-shared libraries.
// Verified with two distinct sentinels inside glibc's struct pthread::specific_1stblock window
// (qwords [0..383] from %fs:0, matching upstream Go runtime/cgo/gcc_android.c).
std::once_flag g_go_tls_reserve_once;
std::atomic<bool> g_go_tls_ready{false};
std::atomic<bool> g_go_tls_claimed{false};
pthread_key_t g_go_tls_key{};
size_t g_go_tls_offset = 0;

void thread_tls_destructor(void* raw_state) {
    auto* state = static_cast<ThreadTlsState*>(raw_state);
    if (!state) return;

    ::pthread_setspecific(g_tls_key, state);

    GuestTlsRegistry::instance().run_thread_atexit();

    ::pthread_setspecific(g_tls_key, nullptr);

    for (auto [id, blk] : state->blocks) {
        std::free(blk);
    }
    delete state;
}

void ensure_tls_key() {
    std::call_once(g_tls_key_once, []() {
        ::pthread_key_create(&g_tls_key, &thread_tls_destructor);
    });
}

ThreadTlsState* get_or_create_thread_state() {
    ensure_tls_key();
    auto* state = static_cast<ThreadTlsState*>(::pthread_getspecific(g_tls_key));
    if (!state) {
        state = new ThreadTlsState();
        ::pthread_setspecific(g_tls_key, state);
    }
    return state;
}

size_t normalize_alignment(size_t align) {
    size_t min_align = sizeof(void*);
    if (align < min_align) return min_align;
    if ((align & (align - 1)) != 0) {
        size_t p = min_align;
        while (p < align && p < (1u << 20)) {
            p <<= 1;
        }
        align = p;
    }
    return align;
}

#if defined(__x86_64__)
uint64_t* read_fs_self_base() {
    uint64_t* base = nullptr;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(base));
    return base;
}

int scan_fs_window_for_sentinel(const uint64_t* base, uint64_t sentinel) {
    // glibc struct pthread::specific_1stblock[0..31] sits well within [8..256) qwords (64..2048B)
    // from %fs:0 (verified at 0x318..0x508 on x86_64). Stop immediately on first match so we never
    // read past the end of a worker thread's struct pthread allocation into an adjacent guard page.
    if (!base) return -1;
    for (int i = 8; i < 256; ++i) {
        if (base[i] == sentinel) {
            return i;
        }
    }
    return -1;
}
#endif

}  // namespace

GuestTlsRegistry& GuestTlsRegistry::instance() {
    static GuestTlsRegistry* inst = new GuestTlsRegistry();
    return *inst;
}

GuestTlsRegistry::GuestTlsRegistry() {
    ensure_tls_key();
    reserve_go_tls_key_early();
}

bool GuestTlsRegistry::reserve_go_tls_key_early() {
    std::call_once(g_go_tls_reserve_once, []() {
#if defined(__x86_64__)
        pthread_key_t k{};
        if (::pthread_key_create(&k, nullptr) != 0) {
            return;
        }
        // Only keys 0..31 reside inline inside glibc's struct pthread::specific_1stblock.
        if (static_cast<unsigned>(k) >= 32u) {
            ::pthread_key_delete(k);
            return;
        }

        const uint64_t* tlsbase = read_fs_self_base();
        constexpr uint64_t kSentinelA = 0x23581321345589ull;
        constexpr uint64_t kSentinelB = 0x5A17C0DECAFEBABEull;

        if (!tlsbase || ::pthread_setspecific(k, reinterpret_cast<void*>(kSentinelA)) != 0) {
            ::pthread_key_delete(k);
            return;
        }
        int idx = scan_fs_window_for_sentinel(tlsbase, kSentinelA);
        bool verified = false;
        if (idx >= 8 && ::pthread_setspecific(k, reinterpret_cast<void*>(kSentinelB)) == 0 &&
            tlsbase[idx] == kSentinelB) {
            if (::pthread_setspecific(k, nullptr) == 0 && tlsbase[idx] == 0) {
                verified = true;
            }
        } else {
            ::pthread_setspecific(k, nullptr);
        }

        if (verified) {
            g_go_tls_key = k;
            g_go_tls_offset = static_cast<size_t>(idx) * sizeof(uint64_t);
            g_go_tls_ready.store(true, std::memory_order_release);
        } else {
            ::pthread_key_delete(k);
        }
#endif
    });
    return g_go_tls_ready.load(std::memory_order_acquire);
}

bool GuestTlsRegistry::go_tls_is_ready() const {
    return g_go_tls_ready.load(std::memory_order_acquire);
}

pthread_key_t GuestTlsRegistry::go_tls_reserved_key() const {
    return g_go_tls_key;
}

size_t GuestTlsRegistry::go_tls_verified_offset() const {
    return g_go_tls_offset;
}

bool GuestTlsRegistry::try_claim_go_tls_key(pthread_key_t* out_key) {
    if (!out_key || !g_go_tls_ready.load(std::memory_order_acquire)) {
        return false;
    }
    bool expected = false;
    if (g_go_tls_claimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        *out_key = g_go_tls_key;
        return true;
    }
    return false;
}

uint64_t GuestTlsRegistry::register_module(const void* init_image,
                                           size_t filesz,
                                           size_t memsz,
                                           size_t align) {
    std::lock_guard<std::mutex> lock(g_tls_desc_mu);
    GuestTlsDescriptor desc;
    desc.init_image = init_image;
    desc.filesz = filesz;
    desc.memsz = memsz;
    desc.align = normalize_alignment(align);
    const auto id = next_tls_id++;
    g_tls_descs.emplace(id, desc);
    return id;
}

// Only the owning thread touches its blocks. Module IDs are never reused.
static void prune_blocks(ThreadTlsState& state) {
    if (state.epoch == tls_epoch.load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_tls_desc_mu);
    std::erase_if(state.blocks, [](const auto& block) {
        if (g_tls_descs.contains(block.first)) return false;
        std::free(block.second);
        return true;
    });
    state.epoch = tls_epoch.load(std::memory_order_relaxed);
}

void GuestTlsRegistry::unregister_module(uint64_t module_id) {
    if (!module_id) return;
    {
        std::lock_guard lock(g_tls_desc_mu);
        if (!g_tls_descs.erase(module_id)) return;
        tls_epoch.fetch_add(1, std::memory_order_release);
    }
    if (auto* state = static_cast<ThreadTlsState*>(::pthread_getspecific(g_tls_key)))
        prune_blocks(*state);
}

void* GuestTlsRegistry::get_tls_addr(uint64_t module_id, uint64_t offset) {
    if (module_id == 0) return nullptr;
    ThreadTlsState* state = get_or_create_thread_state();
    prune_blocks(*state);
    if (auto it = state->blocks.find(module_id); it != state->blocks.end()) {
        return static_cast<uint8_t*>(it->second) + offset;
    }

    // Keep the initialization image mapped until the copy has completed.
    std::lock_guard lock(g_tls_desc_mu);
    auto it = g_tls_descs.find(module_id);
    if (it == g_tls_descs.end()) return nullptr;
    const auto& desc = it->second;

    const size_t alloc_size = std::max<size_t>(desc.memsz, 1);
    void* mem = nullptr;
    if (::posix_memalign(&mem, desc.align, alloc_size) != 0 || !mem) {
        return nullptr;
    }
    if (desc.filesz > 0 && desc.init_image != nullptr) {
        std::memcpy(mem, desc.init_image, desc.filesz);
    }
    if (desc.memsz > desc.filesz) {
        std::memset(static_cast<uint8_t*>(mem) + desc.filesz, 0, desc.memsz - desc.filesz);
    }

    state->blocks.emplace(module_id, mem);
    return static_cast<uint8_t*>(mem) + offset;
}

void* GuestTlsRegistry::peek_tls_block(uint64_t module_id) const {
    if (module_id == 0) return nullptr;
    ensure_tls_key();
    auto* state = static_cast<ThreadTlsState*>(::pthread_getspecific(g_tls_key));
    if (!state) return nullptr;
    prune_blocks(*state);
    const auto it = state->blocks.find(module_id);
    return it == state->blocks.end() ? nullptr : it->second;
}

int GuestTlsRegistry::register_thread_atexit(uintptr_t pc, uintptr_t obj, uintptr_t dso,
                                             InvokeDtor invoke) {
    if (!pc) return 0;
    auto* state = get_or_create_thread_state();
    state->dtors.push_back({pc, obj, invoke, dl::retain(pc, dso)});
    return 0;
}

void GuestTlsRegistry::run_thread_atexit() {
    auto* state = static_cast<ThreadTlsState*>(::pthread_getspecific(g_tls_key));
    if (!state) return;
    // A destructor can register more destructors. Use the same bound as Dynarmic.
    for (size_t n = 0; n < 4096 && !state->dtors.empty(); ++n) {
        auto entry = std::move(state->dtors.back());
        state->dtors.pop_back();
        entry.invoke(entry.pc, entry.obj);
    }
    state->dtors.clear();
}

extern "C" void* bionic_tls_get_addr(const GuestTlsIndex* idx) {
    if (!idx) return nullptr;
    return GuestTlsRegistry::instance().get_tls_addr(idx->ti_module, idx->ti_offset);
}

extern "C" int bionic_cxa_thread_atexit_impl(void (*dtor)(void*), void* obj, void* dso_handle) {
    return GuestTlsRegistry::instance().register_thread_atexit(
        uintptr_t(dtor), uintptr_t(obj), uintptr_t(dso_handle), [](uintptr_t pc, uintptr_t arg) {
            reinterpret_cast<void (*)(void*)>(pc)(reinterpret_cast<void*>(arg));
        });
}

}  // namespace artlet::guest
