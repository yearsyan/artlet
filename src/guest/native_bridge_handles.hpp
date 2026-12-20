// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "guest/guest_module.hpp"

namespace artlet::guest {

// One registry per NativeBridge, shared by all execution backends. No loader
// callbacks run under this lock. In particular, a host lookup must not wait
// for constructors or IFUNC resolvers running on another thread.
class NativeBridgeHandles {
public:
    void* open(const std::shared_ptr<GuestModule>& module) {
        if (!module) return nullptr;
        void* key = &module->art_handle;
        std::lock_guard lock(mu_);
        auto it = entries_.try_emplace(key, module).first;
        auto& count = it->second.references;
        if (count == UINT32_MAX) return nullptr;
        ++count;
        return key;
    }

    // Even at zero references this address must never reach host dlsym.
    // Compare keys without dereferencing unknown pointers from the host.
    bool owns(void* handle) const {
        std::lock_guard lock(mu_);
        return entries_.contains(handle);
    }

    std::shared_ptr<GuestModule> lookup(void* handle) const {
        std::lock_guard lock(mu_);
        auto it = entries_.find(handle);
        if (it == entries_.end() || !it->second.references) return {};
        return it->second.module;
    }

    bool close(void* handle) {
        std::lock_guard lock(mu_);
        auto it = entries_.find(handle);
        if (it == entries_.end() || !it->second.references) return false;
        --it->second.references;
        return true;
    }

private:
    struct Entry {
        explicit Entry(const std::shared_ptr<GuestModule>& mod) : module(mod) {}
        std::shared_ptr<GuestModule> module;
        uint32_t references = 0;
    };
    mutable std::mutex mu_;
    std::unordered_map<void*, Entry> entries_;
};

}  // namespace artlet::guest
