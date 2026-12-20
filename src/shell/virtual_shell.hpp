#pragma once

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "shell/shell_context.hpp"
#include "shell/virtual_fs.hpp"

namespace artlet::shell {

// Lightweight lazy log ring buffer for `logcat` (zero allocation unless appended to).
class LogRingBuffer {
public:
    struct Entry {
        int64_t timestamp_ms = 0;
        uint32_t uid = 0;
        int32_t pid = 0;
        char level = 'I';
        std::string tag;
        std::string message;
        uint64_t seq = 0;
    };

    void append(Entry entry);
    std::vector<Entry> snapshot(uint32_t filter_uid_only, size_t max_lines = 0) const;
    // Blocks up to timeout_ms waiting for entries with seq > after_seq (or cancellation).
    void wait_after(uint64_t after_seq,
                    uint32_t filter_uid_only,
                    std::atomic<bool>* cancelled,
                    std::vector<Entry>* out,
                    int timeout_ms = 100) const;
    void clear();
    void notify_all();

private:
    static constexpr size_t kMaxEntries = 2048;
    mutable std::mutex mu_;
    mutable std::condition_variable cv_;
    uint64_t next_seq_ = 1;
    std::deque<Entry> entries_;
};

// Lazy, capability-gated Android virtual shell shared by adbd and in-app exec/popen.
// Zero threads and zero disk I/O at construction; builtin dispatch table lives in .rodata.
class VirtualShellEngine {
public:
    explicit VirtualShellEngine(ShellEnvConfig config);

    int execute(const std::string& command_line,
                const CallerIdentity& caller,
                const ShellStreams& streams,
                ShellSessionState* session = nullptr);

    // Executes an already-tokenized argv vector directly (used by Java Runtime.exec / ProcessBuilder)
    // without shell re-quoting; `sh -c <cmd>` still parses <cmd> while inheriting caller identity.
    int execute_argv(const std::vector<std::string>& argv,
                     const CallerIdentity& caller,
                     const ShellStreams& streams,
                     ShellSessionState* session = nullptr);

    VirtualFs& vfs() { return vfs_; }
    const VirtualFs& vfs() const { return vfs_; }
    const ShellEnvConfig& config() const { return config_; }
    LogRingBuffer& logs() { return external_logs_ ? *external_logs_ : logs_; }
    void set_external_log_buffer(LogRingBuffer* buf) { external_logs_ = buf; }
    void set_on_logcat_invoked(std::function<void()> cb) { on_logcat_invoked_ = std::move(cb); }
    void set_scrcpy_handler(
        std::function<int(const std::vector<std::string>&, const ShellStreams&)> cb) {
        config_.scrcpy_handler = std::move(cb);
    }

    std::string get_property(const std::string& key, const CallerIdentity& caller) const;
    std::vector<std::pair<std::string, std::string>> list_properties(
        const CallerIdentity& caller) const;
    bool set_property(const std::string& key, const std::string& value);

    static bool has_builtin(std::string_view name);
    static const std::vector<std::string_view>& builtin_names();

private:
    int execute_pipeline_list(const std::string& command_line,
                              const CallerIdentity& caller,
                              const ShellStreams& streams,
                              ShellSessionState& session,
                              int depth);

    int invoke_builtin(const std::vector<std::string>& argv,
                       const CallerIdentity& caller,
                       const ShellStreams& streams,
                       ShellSessionState& session,
                       int depth);

    std::unordered_map<std::string, std::string> build_base_properties() const;
    static bool is_app_public_property(std::string_view key);

    ShellEnvConfig config_;
    VirtualFs vfs_;
    mutable std::mutex state_mu_;
    std::unordered_map<std::string, std::string> prop_overrides_;
    std::unordered_map<std::string, std::string> settings_store_;
    LogRingBuffer logs_;
    LogRingBuffer* external_logs_ = nullptr;
    std::function<void()> on_logcat_invoked_;
};

// Stateful interactive shell session (used by interactive `adb shell`).
class VirtualShellSession {
public:
    VirtualShellSession(VirtualShellEngine& engine, CallerIdentity caller, bool pty_echo = false);

    std::string prompt() const;

    // Feeds raw input bytes from PTY/stdin; invokes streams.write_stdout / write_stderr.
    // Returns false when the session exits (via `exit`, `logout`, or Ctrl+D on empty line).
    bool feed_input(const char* data,
                    size_t len,
                    const ShellStreams& streams,
                    int* out_exit_code);

private:
    VirtualShellEngine& engine_;
    CallerIdentity caller_;
    ShellSessionState state_;
    std::string line_buf_;
    bool pty_echo_ = false;
    bool closed_ = false;
};

}  // namespace artlet::shell
