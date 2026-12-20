#pragma once
#include <cstdint>
#include <mutex>
#include <vector>

namespace artlet::guest {

// Keep guest PCs out of the host C++ runtime. A destructor may recursively
// finalize a DSO or register more handlers, so release the lock before entry.
class Arm64AtExit {
    struct Entry { uint64_t pc, arg, dso; };
    std::mutex mu_;
    std::vector<Entry> pending_;
public:
    int add(uint64_t pc, uint64_t arg, uint64_t dso) {
        if (!pc) return 0;
        std::lock_guard guard(mu_);
        pending_.push_back({pc,arg,dso});
        return 0;
    }
    template<class Invoke>
    bool finalize(uint64_t dso, Invoke invoke) {
        return finalize_matching([&](uint64_t owner, uint64_t) { return !dso || dso == owner; }, invoke);
    }
    template<class Module, class Invoke>
    bool finalize_image(const Module& m, Invoke invoke) {
        return finalize_matching([&](uint64_t dso, uint64_t pc) {
            return m.contains_address(dso ? dso : pc);
        }, invoke);
    }
private:
    template<class Matches, class Invoke>
    bool finalize_matching(Matches matches, Invoke invoke) {
        for (;;) {
            Entry next{};
            {
                std::lock_guard guard(mu_);
                for (size_t i = pending_.size(); i-- > 0;) {
                    if (matches(pending_[i].dso, pending_[i].pc)) {
                        next = pending_[i];
                        pending_.erase(pending_.begin()+i);
                        break;
                    }
                }
            }
            if (!next.pc) return true;
            if (!invoke(next.pc, next.arg)) return false;
        }
    }
};
} // namespace artlet::guest
