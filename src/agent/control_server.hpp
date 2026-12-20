#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

#include "agent/json.hpp"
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
    void serve_loop();
    void handle_client(int client_fd);
    RpcResponse dispatch(const json::Value& req);

    std::filesystem::path socket_path_;
    runtime::IRuntimeBackend& backend_;
    int listen_fd_ = -1;
    int aux_listen_fd_ = -1;
    std::function<void()> aux_on_readable_;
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
