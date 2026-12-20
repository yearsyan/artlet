#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "shell/virtual_shell.hpp"

namespace artlet::adb {

// Bidirectional byte stream over an ADB transport channel (used by localabstract & reverse tunnels).
class AdbStream {
public:
    virtual ~AdbStream() = default;
    virtual bool write_all(const void* data, size_t len) = 0;
    virtual bool read_exact(void* dst, size_t len) = 0;
    virtual size_t read_some(void* dst, size_t cap) = 0;
    virtual void close() = 0;
    virtual bool is_closed() const = 0;
};

struct AdbServerConfig {
    // 0 = auto-select first available emulator odd port (5555..5585, fallback ephemeral).
    uint16_t port = 0;
    // If true, asynchronously notify local adb server on 127.0.0.1:5037 via host:emulator:<port>.
    bool notify_local_adb_server = true;
    // If true, share VirtualShellHost::instance().engine() with in-app popen/Runtime.exec/logcat.
    bool use_shared_host = false;
    shell::ShellEnvConfig shell_env;
};

// Standard device-side ADB transport server (loopback-only 127.0.0.1).
// Designed for zero idle overhead: exposes listen_fd() + on_listen_readable() so
// ControlServer's existing poll loop accepts connections without spawning an extra idle thread.
class AdbDeviceServer {
public:
    AdbDeviceServer() = default;
    ~AdbDeviceServer();

    AdbDeviceServer(const AdbDeviceServer&) = delete;
    AdbDeviceServer& operator=(const AdbDeviceServer&) = delete;

    bool start(const AdbServerConfig& config, std::string* error = nullptr);
    void stop();

    int listen_fd() const { return listen_fd_; }
    uint16_t bound_port() const { return bound_port_; }
    bool running() const { return running_.load(std::memory_order_acquire); }

    // Called from ControlServer's poll loop (or test harness) when listen_fd() is readable.
    void on_listen_readable();

    // Access the lazily-initialized VirtualShellEngine (e.g. for appending logcat lines).
    shell::VirtualShellEngine& shell_engine();

    // In-process virtual localabstract listener API (for `adb forward tcp:X localabstract:NAME`).
    using LocalAbstractAcceptCb = std::function<void(std::shared_ptr<AdbStream>)>;
    bool register_localabstract_listener(const std::string& name, LocalAbstractAcceptCb cb);
    void unregister_localabstract_listener(const std::string& name);

    // Device-initiated reverse stream (for `adb reverse localabstract:NAME tcp:X`).
    // Sends A_OPEN(remote_spec) back to the connected ADB host and waits for A_OKAY.
    std::shared_ptr<AdbStream> open_reverse_stream(const std::string& local_spec,
                                                   int timeout_ms = 5000);

private:
    struct Connection;
    struct ReverseRule {
        std::weak_ptr<Connection> conn;
        std::string local_spec;   // e.g. "localabstract:scrcpy_12345678"
        std::string remote_spec;  // e.g. "tcp:27183"
    };

    void reap_finished_connections_locked();
    void start_async_host_notify(uint16_t port);
    bool add_reverse_rule(const std::shared_ptr<Connection>& conn,
                          const std::string& local_spec,
                          const std::string& remote_spec,
                          bool norebind,
                          std::string* error);
    bool remove_reverse_rule(const std::string& local_spec);
    void remove_all_reverse_rules(const Connection* only_for_conn = nullptr);
    std::string format_reverse_rules() const;
    LocalAbstractAcceptCb find_localabstract_listener(const std::string& name);

    AdbServerConfig config_;
    int listen_fd_ = -1;
    uint16_t bound_port_ = 0;
    std::atomic<bool> running_{false};

    std::mutex engine_mu_;
    std::unique_ptr<shell::VirtualShellEngine> shell_engine_;

    std::mutex conns_mu_;
    std::vector<std::shared_ptr<Connection>> connections_;

    mutable std::mutex routes_mu_;
    std::unordered_map<std::string, ReverseRule> reverse_rules_;
    std::unordered_map<std::string, LocalAbstractAcceptCb> localabstract_listeners_;

    std::thread notify_thread_;
};

}  // namespace artlet::adb
