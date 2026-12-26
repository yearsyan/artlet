#include "guest/abi/bionic_mutex.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace artlet::guest {
namespace {

constexpr uint32_t kBionicMutexTypeNormal = 0;
constexpr uint32_t kBionicMutexTypeRecursive = 1;
constexpr uint32_t kBionicMutexTypeErrorCheck = 2;
constexpr uint32_t kBionicStaticRecursiveMagic = 0x4000u;
constexpr uint32_t kBionicStaticErrorCheckMagic = 0x8000u;

constexpr size_t kMutexShards = 64;
struct alignas(64) MutexShard {
    std::mutex mu;
    std::unordered_map<const void*, std::shared_ptr<HostMutex>> reg;
    std::atomic<uint64_t> generation{1};
};
std::array<MutexShard, kMutexShards> g_mutex_shards;

// A weak reference never prolongs the lifetime of a destroyed mutex. A
// generation is still needed if another caller pins the old object while
// the guest reuses its address. Late pthread destructors bypass this cache.
struct MutexEntry {
    const void* address = nullptr;
    uint64_t generation = 0;
    std::weak_ptr<HostMutex> mutex;
};
thread_local bool cache_destroyed = false;
struct MutexCache {
    std::array<MutexEntry, kMutexShards> entries;
    ~MutexCache() { cache_destroyed = true; }
};

MutexShard& mutex_shard(const void* guest_mutex) {
    uint64_t h = reinterpret_cast<uintptr_t>(guest_mutex) >> 2;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return g_mutex_shards[h & (kMutexShards - 1)];
}

}  // namespace

std::shared_ptr<HostMutex> get_or_create_host_mutex(void* guest_mutex) {
    MutexShard& shard = mutex_shard(guest_mutex);
    MutexEntry* entry = nullptr;
    if (!cache_destroyed) {
        static thread_local MutexCache cache;
        entry = &cache.entries[&shard - g_mutex_shards.data()];
        if (entry->address == guest_mutex &&
            entry->generation == shard.generation.load(std::memory_order_acquire)) {
            if (auto hm = entry->mutex.lock()) return hm;
        }
    }
    std::lock_guard<std::mutex> lock(shard.mu);
    auto it = shard.reg.find(guest_mutex);
    if (it != shard.reg.end()) {
        if (entry) *entry = {guest_mutex, shard.generation.load(std::memory_order_relaxed), it->second};
        return it->second;
    }

    uint32_t first_word = 0;
    std::memcpy(&first_word, guest_mutex, sizeof(first_word));

    pthread_mutexattr_t attr;
    ::pthread_mutexattr_init(&attr);
    if ((first_word & 0xC000u) == kBionicStaticRecursiveMagic) {
        ::pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    } else if ((first_word & 0xC000u) == kBionicStaticErrorCheckMagic) {
        ::pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
    } else {
        ::pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_NORMAL);
    }

    auto hm = std::make_shared<HostMutex>();
    hm->error_check = (first_word & 0xC000u) == kBionicStaticErrorCheckMagic;
    if (::pthread_mutex_init(&hm->native, &attr) == 0) {
        hm->initialized = true;
    }
    ::pthread_mutexattr_destroy(&attr);
    shard.reg.emplace(guest_mutex, hm);
    return hm;
}

extern "C" int bionic_pthread_mutexattr_init(long* attr) {
    if (!attr) return EINVAL;
    *attr = static_cast<long>(kBionicMutexTypeNormal);
    return 0;
}

extern "C" int bionic_pthread_mutexattr_destroy(long* attr) {
    if (!attr) return EINVAL;
    *attr = 0;
    return 0;
}

extern "C" int bionic_pthread_mutexattr_settype(long* attr, int type) {
    if (!attr) return EINVAL;
    if (type < 0 || type > 2) return EINVAL;
    *attr = (*attr & ~0xFFL) | (type & 0xFFL);
    return 0;
}

extern "C" int bionic_pthread_mutexattr_gettype(const long* attr, int* type) {
    if (!attr || !type) return EINVAL;
    *type = static_cast<int>(*attr & 0xFFL);
    return 0;
}

extern "C" int bionic_pthread_mutexattr_setpshared(long* attr, int pshared) {
    if (!attr) return EINVAL;
    *attr = (*attr & ~0xFF00L) | ((static_cast<long>(pshared) & 0xFFL) << 8);
    return 0;
}

extern "C" int bionic_pthread_mutexattr_getpshared(const long* attr, int* pshared) {
    if (!attr || !pshared) return EINVAL;
    *pshared = static_cast<int>((*attr >> 8) & 0xFFL);
    return 0;
}

extern "C" int bionic_pthread_mutex_init(void* guest_mutex, const long* attr) {
    if (!guest_mutex) return EINVAL;
    pthread_mutexattr_t hattr;
    ::pthread_mutexattr_init(&hattr);
    int btype = attr ? static_cast<int>(*attr & 0xFFL) : static_cast<int>(kBionicMutexTypeNormal);
    if (btype == static_cast<int>(kBionicMutexTypeRecursive)) {
        ::pthread_mutexattr_settype(&hattr, PTHREAD_MUTEX_RECURSIVE);
    } else if (btype == static_cast<int>(kBionicMutexTypeErrorCheck)) {
        ::pthread_mutexattr_settype(&hattr, PTHREAD_MUTEX_ERRORCHECK);
    } else {
        ::pthread_mutexattr_settype(&hattr, PTHREAD_MUTEX_NORMAL);
    }
    auto hm = std::make_shared<HostMutex>();
    hm->error_check = btype == static_cast<int>(kBionicMutexTypeErrorCheck);
    int rc = ::pthread_mutex_init(&hm->native, &hattr);
    ::pthread_mutexattr_destroy(&hattr);
    if (rc == 0) {
        hm->initialized = true;
        MutexShard& shard = mutex_shard(guest_mutex);
        std::lock_guard<std::mutex> lock(shard.mu);
        shard.reg[guest_mutex] = std::move(hm);
        shard.generation.fetch_add(1, std::memory_order_release);
    }
    return rc;
}

extern "C" int bionic_pthread_mutex_destroy(void* guest_mutex) {
    if (!guest_mutex) return EINVAL;
    std::shared_ptr<HostMutex> hm;
    {
        MutexShard& shard = mutex_shard(guest_mutex);
        std::lock_guard<std::mutex> lock(shard.mu);
        auto it = shard.reg.find(guest_mutex);
        if (it == shard.reg.end()) {
            return 0;
        }
        hm = std::move(it->second);
        shard.reg.erase(it);
        shard.generation.fetch_add(1, std::memory_order_release);
    }
    // HostMutex destructor destroys native mutex once all concurrent references drop.
    return 0;
}

extern "C" int bionic_pthread_mutex_lock(void* guest_mutex) {
    if (!guest_mutex) return EINVAL;
    auto hm = get_or_create_host_mutex(guest_mutex);
    return ::pthread_mutex_lock(&hm->native);
}

extern "C" int bionic_pthread_mutex_trylock(void* guest_mutex) {
    if (!guest_mutex) return EINVAL;
    auto hm = get_or_create_host_mutex(guest_mutex);
    return ::pthread_mutex_trylock(&hm->native);
}

extern "C" int bionic_pthread_mutex_unlock(void* guest_mutex) {
    if (!guest_mutex) return EINVAL;
    auto hm = get_or_create_host_mutex(guest_mutex);
    return ::pthread_mutex_unlock(&hm->native);
}

}  // namespace artlet::guest
