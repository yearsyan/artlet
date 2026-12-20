#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace artlet::guest::compat {

// Loaders and syscall handlers can hold guest locks or run on unattached
// threads. Never call into the VM here. Copy a bounded snapshot at report time.
struct Counters {
    std::map<std::string, uint64_t> events;
    std::map<std::string, uint64_t> overflowByTier;
};

inline std::atomic<bool> enabled{false};
inline std::mutex mutex;
inline Counters counters;

inline std::string identifier(std::string_view name) {
    if (name.empty() || name.size() > 160 ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.$@-")
            != name.npos) return "<other>";
    return std::string(name);
}

inline std::string module(std::string_view path) {
    auto name = path.substr(path.find_last_of('/') + 1);
    return name.ends_with(".so") ? identifier(name) : "<module>";
}

inline void record(const std::string& key) {
    std::lock_guard lock(mutex);
    auto it = counters.events.find(key);
    if (it != counters.events.end()) ++it->second;
    else if (counters.events.size() < 256) counters.events.emplace(key, 1);
    else ++counters.overflowByTier[key.substr(0, key.find(' '))];
}

inline void missing_import(std::string_view owner, std::string_view name) {
    if (enabled.load(std::memory_order_relaxed))
        record("UNSUPPORTED ELF:" + module(owner) + "#" + identifier(name));
}

inline void missing_symbol(const char* name, bool versioned) {
    if (name && enabled.load(std::memory_order_relaxed))
        record(std::string("UNSUPPORTED ") + (versioned ? "dlvsym#" : "dlsym#") + identifier(name));
}

// Only fixed registration names are accepted here, never call arguments.
inline void degraded(const char* name, const char* tier) {
    if (enabled.load(std::memory_order_relaxed))
        record(std::string(tier) + " libc#" + name);
}

// Generate one entry point per symbol so the report can identify the
// actual fallback without capturing any guest arguments.
enum class Fallback { Denied, Unsupported, Spawn, Default, NoOp };
template <auto SetError, Fallback Kind>
int fallback(const char* name) {
    if constexpr (Kind == Fallback::Denied) {
        degraded(name, "DENIED");
        SetError(1); // Linux EPERM
        return -1;
    } else if constexpr (Kind == Fallback::Unsupported || Kind == Fallback::Spawn) {
        degraded(name, "UNSUPPORTED");
        if constexpr (Kind == Fallback::Spawn) return 38;
        SetError(38); // Linux ENOSYS
        return -1;
    } else {
        degraded(name, Kind == Fallback::Default ? "STUB_DEFAULT" : "NO_OP");
        return 0;
    }
}

inline void missing_syscall(uint64_t nr, const char* abi = "arm64") {
    if (enabled.load(std::memory_order_relaxed))
        record(std::string("UNSUPPORTED Linux.") + abi + ".syscall#" + std::to_string(nr));
}

inline Counters snapshot() {
    std::lock_guard lock(mutex);
    return counters;
}

}  // namespace artlet::guest::compat
