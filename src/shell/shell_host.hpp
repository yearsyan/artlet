#pragma once

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "shell/virtual_shell.hpp"

namespace artlet::shell {

// Process-wide lazy host unifying VirtualShellEngine across:
//   1. External `adb shell` (CallerRole::AdbShell)
//   2. In-app NDK popen / pclose / system (CallerRole::App)
//   3. In-app Java Runtime.exec / ProcessBuilder / UNIXProcess (CallerRole::App)
//   4. Shared android.util.Log -> LogRingBuffer (strictly off unless enabled lazily)
//
// Startup cost when unused: zero threads, zero pipes, zero VirtualShellEngine allocation.
class VirtualShellHost {
public:
    static VirtualShellHost& instance();

    // Lightweight metadata registration at backend startup (allocates nothing).
    void configure(ShellEnvConfig config);
    void update_package_name(const std::string& package_name);
    void reset();

    // Lazily instantiates the shared VirtualShellEngine on first real use.
    VirtualShellEngine& engine();

    // Fast-path atomic gate for android.util.Log mirroring into LogRingBuffer.
    void enable_log_capture(bool enabled) {
        log_capture_enabled_.store(enabled, std::memory_order_release);
    }
    bool log_capture_enabled() const {
        return log_capture_enabled_.load(std::memory_order_acquire);
    }
    void append_log(LogRingBuffer::Entry entry);
    LogRingBuffer& log_buffer() { return log_buffer_; }

    // NDK guest sandboxed shell hooks (always execute as CallerRole::App, zero fork()).
    static FILE* app_popen(const char* command, const char* mode);
    static int app_pclose(FILE* stream);
    static int app_system(const char* command);

    // Java java.lang.UNIXProcess sandbox hooks (always execute as CallerRole::App, zero fork()).
    // Follows OpenJDK UNIXProcess_md.c contract for std_fds[0..2] (-1 => create pipe and return parent fd).
    int spawn_java_process(const std::vector<std::string>& argv,
                           const std::vector<std::string>& env_vars,
                           const std::string& cwd,
                           int std_fds[3],
                           bool redirect_error_stream,
                           std::string* error);
    int wait_java_process(int pid);
    void destroy_java_process(int pid);

private:
    VirtualShellHost() = default;
    ~VirtualShellHost();

    struct PopenHandle;
    struct JavaProcessHandle;

    CallerIdentity current_app_identity_locked() const;

    mutable std::mutex mu_;
    ShellEnvConfig config_;
    bool configured_ = false;
    std::unique_ptr<VirtualShellEngine> engine_;
    std::atomic<bool> log_capture_enabled_{false};
    LogRingBuffer log_buffer_;

    std::mutex popen_mu_;
    std::unordered_map<FILE*, std::shared_ptr<PopenHandle>> popen_handles_;

    std::mutex proc_mu_;
    int next_virtual_pid_ = 200000;
    std::unordered_map<int, std::shared_ptr<JavaProcessHandle>> java_procs_;
};

}  // namespace artlet::shell
