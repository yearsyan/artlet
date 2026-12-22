#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "agent/json.hpp"
#include "agent/ui_selector.hpp"
#include "runtime/backend.hpp"

namespace artlet::agent {

struct RpcResponse {
    json::Value payload;
    int attached_fd = -1;  // Owned by caller when received from client call; must close() if >= 0.
    pal::SharedMemory owned_shm;  // Keeps immutable snapshot memfd alive on server until sendmsg() finishes.

    RpcResponse() = default;
    RpcResponse(json::Value p, int fd = -1, pal::SharedMemory shm = {})
        : payload(std::move(p)), attached_fd(fd), owned_shm(std::move(shm)) {}
};

// In-process Unix Domain Socket JSON-RPC 2.0 + memfd (SCM_RIGHTS) control server.
class ControlServer {
public:
    ControlServer(std::filesystem::path socket_path, runtime::IRuntimeBackend& backend);
    ~ControlServer();

    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    bool start(std::string* error = nullptr);
    void stop();

    // Optional auxiliary listening FD polled in ControlServer's existing loop (zero extra thread).
    // Must be configured before start().
    void set_aux_listener(int fd, std::function<void()> on_readable);
    void request_stop() { stop_requested_.store(true, std::memory_order_release); }

    bool stop_requested() const { return stop_requested_.load(std::memory_order_acquire); }
    const std::filesystem::path& socket_path() const { return socket_path_; }

private:
    struct PendingWait {
        int client_fd = -1;
        json::Value id;
        NodeSelector selector;
        bool gone = false;
        std::string activity;
        bool wait_change = false;
        bool include_tree = false;
        bool compact = false;
        bool interactive_only = false;
        uint64_t base_frame_id = 0;
        uint64_t base_tree_version = 0;
        std::string base_activity;
        std::chrono::steady_clock::time_point start_tp;
        std::chrono::steady_clock::time_point deadline;
        std::chrono::steady_clock::time_point next_poll_tp;
        int64_t interval_ms = 100;
        uint64_t eval_count = 0;
    };

    void serve_loop();
    // Returns true if client_fd should be closed by caller; false if ownership moved to pending_waits_.
    bool handle_client(int client_fd, bool* out_mutated);
    bool evaluate_wait(PendingWait& pw, RpcResponse* out_resp);
    void service_pending_waits(bool force_now);
    RpcResponse dispatch(const json::Value& req);

    std::filesystem::path socket_path_;
    runtime::IRuntimeBackend& backend_;
    int listen_fd_ = -1;
    int aux_listen_fd_ = -1;
    std::function<void()> aux_on_readable_;
    std::vector<PendingWait> pending_waits_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::thread server_thread_;
};

// Client helper used by `artlet ctl` and integration tests.
bool send_rpc(const std::filesystem::path& socket_path,
              const std::string& method,
              const json::Value& params,
              RpcResponse* out_response,
              std::string* error = nullptr);

}  // namespace artlet::agent
