#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "runtime/backend.hpp"

namespace artlet::gfx {

// Thread-safe fan-out broadcaster over IRuntimeBackend::set_frame_commit_listener.
// Allows SDL3 window presentation and one or more in-process scrcpy bridges to receive
// event-driven frame commit notifications simultaneously without overwriting each other.
//
// Lock ordering (strict DAG, deadlock-free):
//   Hub::mu_ -> BackendState::mu
//   Hub::mu_ -> IRuntimeBackend::listener_mu_ -> BackendState::mu
class FrameCommitHub {
public:
    class Subscription {
    public:
        Subscription() = default;
        Subscription(runtime::IRuntimeBackend* backend, uint64_t id)
            : backend_(backend), id_(id) {}
        ~Subscription() { reset(); }

        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;

        Subscription(Subscription&& other) noexcept
            : backend_(std::exchange(other.backend_, nullptr)),
              id_(std::exchange(other.id_, 0)) {}

        Subscription& operator=(Subscription&& other) noexcept {
            if (this != &other) {
                reset();
                backend_ = std::exchange(other.backend_, nullptr);
                id_ = std::exchange(other.id_, 0);
            }
            return *this;
        }

        void reset() {
            if (backend_ && id_ != 0) {
                auto* b = std::exchange(backend_, nullptr);
                const uint64_t id = std::exchange(id_, 0);
                FrameCommitHub::instance().unsubscribe(*b, id);
            }
        }

        explicit operator bool() const { return backend_ != nullptr && id_ != 0; }

    private:
        runtime::IRuntimeBackend* backend_ = nullptr;
        uint64_t id_ = 0;
    };

    static FrameCommitHub& instance() {
        static auto* hub = new FrameCommitHub();
        return *hub;
    }

    Subscription subscribe(runtime::IRuntimeBackend& backend,
                           runtime::IRuntimeBackend::FrameCommitListener listener) {
        if (!listener) return {};
        std::lock_guard<std::mutex> hub_lock(mu_);
        auto& state = states_[&backend];
        const bool need_install = !state;
        if (!state) {
            state = std::make_shared<BackendState>();
        }
        const uint64_t id = ++next_id_;
        {
            std::lock_guard<std::mutex> st_lock(state->mu);
            state->listeners.push_back(Entry{id, std::move(listener)});
        }
        if (need_install) {
            auto st_copy = state;
            backend.set_frame_commit_listener([st_copy](uint64_t fid) {
                st_copy->dispatch(fid);
            });
        }
        return Subscription(&backend, id);
    }

private:
    struct Entry {
        uint64_t id = 0;
        runtime::IRuntimeBackend::FrameCommitListener cb;
    };

    struct BackendState {
        std::mutex mu;
        std::vector<Entry> listeners;

        void dispatch(uint64_t frame_id) {
            std::lock_guard<std::mutex> lock(mu);
            for (const auto& entry : listeners) {
                if (entry.cb) entry.cb(frame_id);
            }
        }
    };

    void unsubscribe(runtime::IRuntimeBackend& backend, uint64_t id) {
        std::lock_guard<std::mutex> hub_lock(mu_);
        auto it = states_.find(&backend);
        if (it == states_.end()) return;
        auto state = it->second;
        bool now_empty = false;
        {
            // Holding state->mu guarantees any in-flight dispatch of this listener
            // has completed before unsubscribe() returns.
            std::lock_guard<std::mutex> st_lock(state->mu);
            auto& list = state->listeners;
            for (auto lit = list.begin(); lit != list.end(); ++lit) {
                if (lit->id == id) {
                    list.erase(lit);
                    break;
                }
            }
            now_empty = list.empty();
        }
        if (now_empty) {
            backend.set_frame_commit_listener(nullptr);
            states_.erase(it);
        }
    }

    std::mutex mu_;
    uint64_t next_id_ = 0;
    std::unordered_map<runtime::IRuntimeBackend*, std::shared_ptr<BackendState>> states_;
};

}  // namespace artlet::gfx
