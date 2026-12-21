#include "shell/shell_host.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <thread>

namespace artlet::shell {
namespace {

int set_cloexec(int fd) {
    if (fd >= 0) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

bool make_pipe_cloexec(int fds[2]) {
    if (::pipe(fds) != 0) return false;
    set_cloexec(fds[0]);
    set_cloexec(fds[1]);
    return true;
}

void write_all_fd(int fd, const char* data, size_t len) {
    if (fd < 0 || !data || len == 0) return;
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;  // EPIPE or closed reader
        }
        if (n == 0) break;
        off += static_cast<size_t>(n);
    }
}

std::string read_all_fd(int fd, std::atomic<bool>* cancelled) {
    std::string out;
    if (fd < 0) return out;
    char buf[4096];
    while (!cancelled || !cancelled->load(std::memory_order_acquire)) {
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 16u * 1024u * 1024u) break;
    }
    return out;
}

std::string read_nonblocking_available(int fd) {
    std::string out;
    if (fd < 0) return out;
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return out;
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    char buf[4096];
    while (true) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 1024u * 1024u) break;
    }
    ::fcntl(fd, F_SETFL, flags);
    return out;
}

std::string basename_of(const std::string& p) {
    size_t pos = p.rfind('/');
    return pos == std::string::npos ? p : p.substr(pos + 1);
}

bool is_interactive_sh_argv(const std::vector<std::string>& argv) {
    if (argv.empty()) return false;
    const std::string base = basename_of(argv[0]);
    if (base != "sh") return false;
    for (size_t i = 1; i < argv.size(); ++i) {
        if (argv[i] == "-c") return false;
    }
    return true;
}

bool command_expects_stdin_eof(const std::vector<std::string>& argv) {
    if (argv.empty()) return false;
    const std::string base = basename_of(argv[0]);
    if (base == "tr") return true;
    if (base == "cat" || base == "wc" || base == "head" || base == "tail" ||
        base == "sort" || base == "uniq") {
        for (size_t i = 1; i < argv.size(); ++i) {
            if (!argv[i].empty() && argv[i][0] != '-') return false;
        }
        return true;
    }
    return false;
}

}  // namespace

struct VirtualShellHost::PopenHandle {
    std::atomic<bool> cancelled{false};
    int exit_code = 0;
    std::thread worker;
};

struct VirtualShellHost::JavaProcessHandle {
    int pid = 0;
    std::mutex mu;
    std::condition_variable cv;
    bool finished = false;
    int exit_code = 0;
    std::atomic<bool> cancelled{false};
    std::thread worker;
    std::once_flag joined;

    void join_worker() {
        // The Java process reaper and runtime shutdown can both own this handle.
        std::call_once(joined, [this] { worker.join(); });
    }
};

VirtualShellHost& VirtualShellHost::instance() {
    static VirtualShellHost host;
    return host;
}

VirtualShellHost::~VirtualShellHost() {
    reset();
}

void VirtualShellHost::configure(ShellEnvConfig config) {
    std::lock_guard<std::mutex> lock(mu_);
    config_ = std::move(config);
    configured_ = true;
    if (engine_) {
        // Recreate lazily only if previously instantiated (e.g. across unit test runs).
        engine_.reset();
    }
}

void VirtualShellHost::update_package_name(const std::string& package_name) {
    if (package_name.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    config_.package_name = package_name;
}

void VirtualShellHost::reset() {
    log_capture_enabled_.store(false, std::memory_order_release);
    log_buffer_.notify_all();

    {
        std::unordered_map<FILE*, std::shared_ptr<PopenHandle>> handles;
        {
            std::lock_guard<std::mutex> lock(popen_mu_);
            handles.swap(popen_handles_);
        }
        for (auto& [fp, h] : handles) {
            h->cancelled.store(true, std::memory_order_release);
            if (fp) ::fclose(fp);
            if (h->worker.joinable()) h->worker.join();
        }
    }

    {
        std::unordered_map<int, std::shared_ptr<JavaProcessHandle>> procs;
        {
            std::lock_guard<std::mutex> lock(proc_mu_);
            procs.swap(java_procs_);
        }
        for (auto& [pid, p] : procs) {
            p->cancelled.store(true, std::memory_order_release);
            p->join_worker();
        }
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        engine_.reset();
        config_ = {};
        configured_ = false;
    }
    log_buffer_.clear();
}

VirtualShellEngine& VirtualShellHost::engine() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!engine_) {
        engine_ = std::make_unique<VirtualShellEngine>(config_);
        engine_->set_external_log_buffer(&log_buffer_);
        engine_->set_on_logcat_invoked([this]() { enable_log_capture(true); });
    }
    return *engine_;
}

void VirtualShellHost::append_log(LogRingBuffer::Entry entry) {
    if (!log_capture_enabled_.load(std::memory_order_acquire)) return;
    log_buffer_.append(std::move(entry));
}

CallerIdentity VirtualShellHost::current_app_identity_locked() const {
    return CallerIdentity::app(config_.logical_uid, config_.package_name);
}

FILE* VirtualShellHost::app_popen(const char* command, const char* mode) {
    if (!command || !mode || (mode[0] != 'r' && mode[0] != 'w')) {
        errno = EINVAL;
        return nullptr;
    }
    auto& host = instance();
    CallerIdentity caller;
    {
        std::lock_guard<std::mutex> lock(host.mu_);
        if (!host.configured_) {
            errno = ENOSYS;
            return nullptr;
        }
        caller = host.current_app_identity_locked();
    }

    int pfd[2] = {-1, -1};
    if (!make_pipe_cloexec(pfd)) {
        return nullptr;
    }

    const bool is_read = (mode[0] == 'r');
    FILE* stream = ::fdopen(is_read ? pfd[0] : pfd[1], is_read ? "r" : "w");
    if (!stream) {
        int saved = errno;
        ::close(pfd[0]);
        ::close(pfd[1]);
        errno = saved;
        return nullptr;
    }

    auto handle = std::make_shared<PopenHandle>();
    std::string cmd_str(command);
    int worker_fd = is_read ? pfd[1] : pfd[0];

    handle->worker = std::thread([&host, handle, caller, cmd_str = std::move(cmd_str),
                                  is_read, worker_fd]() {
        ShellStreams streams;
        streams.cancelled = &handle->cancelled;
        if (is_read) {
            streams.write_stdout = [worker_fd](const char* d, size_t n) {
                write_all_fd(worker_fd, d, n);
            };
            streams.write_stderr = [](const char*, size_t) {};
            handle->exit_code = host.engine().execute(cmd_str, caller, streams);
        } else {
            streams.stdin_data = read_all_fd(worker_fd, &handle->cancelled);
            streams.write_stdout = [](const char*, size_t) {};
            streams.write_stderr = [](const char*, size_t) {};
            handle->exit_code = host.engine().execute(cmd_str, caller, streams);
        }
        ::close(worker_fd);
    });

    {
        std::lock_guard<std::mutex> lock(host.popen_mu_);
        host.popen_handles_.emplace(stream, std::move(handle));
    }
    return stream;
}

int VirtualShellHost::app_pclose(FILE* stream) {
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    auto& host = instance();
    std::shared_ptr<PopenHandle> handle;
    {
        std::lock_guard<std::mutex> lock(host.popen_mu_);
        auto it = host.popen_handles_.find(stream);
        if (it == host.popen_handles_.end()) {
            errno = ECHILD;
            return -1;
        }
        handle = std::move(it->second);
        host.popen_handles_.erase(it);
    }
    ::fclose(stream);
    if (handle->worker.joinable()) {
        handle->worker.join();
    }
    return (handle->exit_code & 0xFF) << 8;
}

int VirtualShellHost::app_system(const char* command) {
    if (!command) {
        return 1;  // POSIX: shell interpreter is available.
    }
    auto& host = instance();
    CallerIdentity caller;
    {
        std::lock_guard<std::mutex> lock(host.mu_);
        if (!host.configured_) {
            return (127 << 8);
        }
        caller = host.current_app_identity_locked();
    }
    ShellStreams streams;
    streams.write_stdout = [](const char*, size_t) {};
    streams.write_stderr = [](const char*, size_t) {};
    const int rc = host.engine().execute(command, caller, streams);
    return (rc & 0xFF) << 8;
}

int VirtualShellHost::spawn_java_process(const std::vector<std::string>& argv,
                                         const std::vector<std::string>& env_vars,
                                         const std::string& cwd,
                                         int std_fds[3],
                                         bool redirect_error_stream,
                                         std::string* error) {
    if (argv.empty() || !std_fds) {
        if (error) *error = "empty command argv";
        return -1;
    }
    CallerIdentity caller;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!configured_) {
            if (error) *error = "virtual shell host is not configured";
            return -1;
        }
        caller = current_app_identity_locked();
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};

    int child_in_fd = -1;
    int child_out_fd = -1;
    int child_err_fd = -1;

    auto cleanup_fds = [&]() {
        auto close_if = [](int& fd) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        };
        close_if(in_pipe[0]);
        close_if(in_pipe[1]);
        close_if(out_pipe[0]);
        close_if(out_pipe[1]);
        close_if(err_pipe[0]);
        close_if(err_pipe[1]);
        close_if(child_in_fd);
        close_if(child_out_fd);
        close_if(child_err_fd);
    };

    if (std_fds[0] == -1) {
        if (!make_pipe_cloexec(in_pipe)) {
            if (error) *error = std::string("pipe(stdin) failed: ") + std::strerror(errno);
            cleanup_fds();
            return -1;
        }
        child_in_fd = in_pipe[0];
        in_pipe[0] = -1;
    } else {
        child_in_fd = set_cloexec(::dup(std_fds[0]));
    }

    if (std_fds[1] == -1) {
        if (!make_pipe_cloexec(out_pipe)) {
            if (error) *error = std::string("pipe(stdout) failed: ") + std::strerror(errno);
            cleanup_fds();
            return -1;
        }
        child_out_fd = out_pipe[1];
        out_pipe[1] = -1;
    } else {
        child_out_fd = set_cloexec(::dup(std_fds[1]));
    }

    if (redirect_error_stream) {
        child_err_fd = set_cloexec(::dup(child_out_fd));
    } else if (std_fds[2] == -1) {
        if (!make_pipe_cloexec(err_pipe)) {
            if (error) *error = std::string("pipe(stderr) failed: ") + std::strerror(errno);
            cleanup_fds();
            return -1;
        }
        child_err_fd = err_pipe[1];
        err_pipe[1] = -1;
    } else {
        child_err_fd = set_cloexec(::dup(std_fds[2]));
    }

    // Hand parent ends back to OpenJDK UNIXProcess (matches UNIXProcess_md.c contract).
    std_fds[0] = (in_pipe[1] >= 0) ? in_pipe[1] : -1;
    std_fds[1] = (out_pipe[0] >= 0) ? out_pipe[0] : -1;
    std_fds[2] = (err_pipe[0] >= 0) ? err_pipe[0] : -1;

    auto proc = std::make_shared<JavaProcessHandle>();
    // Publish the worker and its PID together, including when reset races launch.
    std::lock_guard<std::mutex> registry_lock(proc_mu_);
    proc->pid = next_virtual_pid_++;
    if (next_virtual_pid_ > 900000) next_virtual_pid_ = 200000;
    const int assigned_pid = proc->pid;
    proc->worker = std::thread([this, proc, caller, argv, env_vars, cwd,
                                child_in_fd, child_out_fd, child_err_fd]() {
        ShellSessionState session;
        if (!cwd.empty()) {
            session.cwd = VirtualFs::normalize_path(cwd, "/");
        }
        for (const auto& kv : env_vars) {
            size_t eq = kv.find('=');
            if (eq != std::string::npos && eq > 0) {
                session.env[kv.substr(0, eq)] = kv.substr(eq + 1);
            }
        }

        ShellStreams streams;
        streams.cancelled = &proc->cancelled;
        streams.write_stdout = [child_out_fd](const char* d, size_t n) {
            write_all_fd(child_out_fd, d, n);
        };
        streams.write_stderr = [child_err_fd](const char* d, size_t n) {
            write_all_fd(child_err_fd, d, n);
        };

        int rc = 0;
        if (is_interactive_sh_argv(argv)) {
            VirtualShellSession sh_session(engine(), caller, false);
            char buf[1024];
            while (!proc->cancelled.load(std::memory_order_acquire)) {
                struct pollfd pfd {};
                pfd.fd = child_in_fd;
                pfd.events = POLLIN;
                int pr = ::poll(&pfd, 1, 50);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pr == 0) continue;
                ssize_t n = ::read(child_in_fd, buf, sizeof(buf));
                if (n <= 0) {
                    const char eof = '\x04';
                    (void)sh_session.feed_input(&eof, 1, streams, &rc);
                    break;
                }
                if (!sh_session.feed_input(buf, static_cast<size_t>(n), streams, &rc)) {
                    break;
                }
            }
        } else {
            if (command_expects_stdin_eof(argv)) {
                streams.stdin_data = read_all_fd(child_in_fd, &proc->cancelled);
            } else {
                streams.stdin_data = read_nonblocking_available(child_in_fd);
            }
            rc = engine().execute_argv(argv, caller, streams, &session);
        }

        if (child_in_fd >= 0) ::close(child_in_fd);
        if (child_out_fd >= 0) ::close(child_out_fd);
        if (child_err_fd >= 0) ::close(child_err_fd);

        {
            std::lock_guard<std::mutex> lock(proc->mu);
            proc->exit_code = rc & 0xFF;
            proc->finished = true;
        }
        proc->cv.notify_all();
    });

    java_procs_.emplace(assigned_pid, proc);
    return assigned_pid;
}

int VirtualShellHost::wait_java_process(int pid) {
    std::shared_ptr<JavaProcessHandle> proc;
    {
        std::lock_guard<std::mutex> lock(proc_mu_);
        auto it = java_procs_.find(pid);
        if (it == java_procs_.end()) return -1;
        proc = it->second;
    }
    int rc = 0;
    {
        std::unique_lock<std::mutex> lock(proc->mu);
        proc->cv.wait(lock, [&]() { return proc->finished; });
        rc = proc->exit_code;
    }
    proc->join_worker();
    {
        std::lock_guard<std::mutex> lock(proc_mu_);
        auto it = java_procs_.find(pid);
        if (it != java_procs_.end() && it->second == proc) java_procs_.erase(it);
    }
    return rc;
}

void VirtualShellHost::destroy_java_process(int pid) {
    std::shared_ptr<JavaProcessHandle> proc;
    {
        std::lock_guard<std::mutex> lock(proc_mu_);
        auto it = java_procs_.find(pid);
        if (it != java_procs_.end()) proc = it->second;
    }
    if (proc) {
        proc->cancelled.store(true, std::memory_order_release);
        log_buffer_.notify_all();
    }
}

}  // namespace artlet::shell
