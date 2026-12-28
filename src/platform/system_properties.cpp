#include "platform/system_properties.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace artlet::platform {
namespace {

std::atomic<int> target_sdk{10000};  // __ANDROID_API_FUTURE__ until a package is bound.

struct PropStore {
    std::mutex mu;
    std::unordered_map<std::string, std::string> values;
};

PropStore& store() {
    static auto* s = new PropStore();
    return *s;
}

}  // namespace

void set_application_target_sdk(int sdk) { target_sdk.store(sdk); }
int application_target_sdk() { return target_sdk.load(); }

void set_system_property(std::string_view key, std::string_view value) {
    if (key.empty()) return;
    auto& s = store();
    std::lock_guard<std::mutex> lock(s.mu);
    s.values[std::string(key)] = std::string(value);
}

int get_system_property(const char* key, char* out, size_t cap) {
    if (!key || !out || cap == 0) return 0;
    out[0] = '\0';
    auto& s = store();
    std::lock_guard<std::mutex> lock(s.mu);
    auto it = s.values.find(key);
    if (it == s.values.end() || it->second.empty()) {
        return 0;
    }
    const size_t n = it->second.size() < (cap - 1) ? it->second.size() : (cap - 1);
    std::memcpy(out, it->second.data(), n);
    out[n] = '\0';
    return static_cast<int>(n);
}

std::vector<std::pair<std::string, std::string>> list_system_properties() {
    auto& s = store();
    std::lock_guard<std::mutex> lock(s.mu);
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(s.values.size());
    for (const auto& [k, v] : s.values) {
        out.emplace_back(k, v);
    }
    return out;
}

}  // namespace artlet::platform
