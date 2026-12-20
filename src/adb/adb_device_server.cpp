#include "adb/adb_device_server.hpp"

#include "adb/scrcpy_bridge.hpp"
#include "shell/shell_host.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string_view>
#include <unordered_map>

#include "runtime/backend.hpp"

namespace artlet::adb {
namespace {

constexpr uint32_t kAdbSync = 0x434e5953u;  // "SYNC"
constexpr uint32_t kAdbCnxn = 0x4e584e43u;  // "CNXN"
constexpr uint32_t kAdbAuth = 0x48545541u;  // "AUTH"
constexpr uint32_t kAdbOpen = 0x4e45504fu;  // "OPEN"
constexpr uint32_t kAdbOkay = 0x59414b4fu;  // "OKAY"
constexpr uint32_t kAdbClse = 0x45534c43u;  // "CLSE"
constexpr uint32_t kAdbWrte = 0x45545257u;  // "WRTE"

constexpr uint32_t kAdbVersionMin = 0x01000000u;
constexpr uint32_t kAdbVersion = 0x01000001u;
constexpr uint32_t kMaxLocalPayload = 1024u * 1024u;
constexpr uint32_t kInitialDelayedAckBytes = 32u * 1024u * 1024u;
constexpr size_t kMaxSyncFileBytes = 256u * 1024u * 1024u;

constexpr uint8_t kShellV2Stdin = 0u;
constexpr uint8_t kShellV2Stdout = 1u;
constexpr uint8_t kShellV2Stderr = 2u;
constexpr uint8_t kShellV2Exit = 3u;
constexpr uint8_t kShellV2CloseStdin = 4u;
constexpr uint8_t kShellV2WindowSize = 5u;

constexpr uint32_t fourcc(const char s[4]) {
    return static_cast<uint32_t>(static_cast<uint8_t>(s[0])) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[3])) << 24);
}

constexpr uint32_t kSyncStat = fourcc("STAT");
constexpr uint32_t kSyncList = fourcc("LIST");
constexpr uint32_t kSyncDent = fourcc("DENT");
constexpr uint32_t kSyncSend = fourcc("SEND");
constexpr uint32_t kSyncRecv = fourcc("RECV");
constexpr uint32_t kSyncData = fourcc("DATA");
constexpr uint32_t kSyncDone = fourcc("DONE");
constexpr uint32_t kSyncOkay = fourcc("OKAY");
constexpr uint32_t kSyncFail = fourcc("FAIL");
constexpr uint32_t kSyncQuit = fourcc("QUIT");

struct AdbHeader {
    uint32_t command = 0;
    uint32_t arg0 = 0;
    uint32_t arg1 = 0;
    uint32_t data_length = 0;
    uint32_t data_check = 0;
    uint32_t magic = 0;
};
static_assert(sizeof(AdbHeader) == 24);

uint32_t compute_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum += data[i];
    return sum;
}

void put_u32_le(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

uint32_t get_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void write_u32_le(uint8_t dst[4], uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

bool banner_has_feature(std::string_view banner, std::string_view feature) {
    const size_t fpos = banner.find("features=");
    if (fpos == std::string_view::npos) return false;
    std::string_view list = banner.substr(fpos + 9u);
    const size_t end = list.find_first_of(";\0", 0, 2);
    if (end != std::string_view::npos) list = list.substr(0, end);
    while (!list.empty()) {
        const size_t comma = list.find(',');
        const std::string_view tok = (comma == std::string_view::npos) ? list : list.substr(0, comma);
        if (tok == feature) return true;
        if (comma == std::string_view::npos) break;
        list.remove_prefix(comma + 1u);
    }
    return false;
}

int set_cloexec(int fd) {
    if (fd >= 0) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

bool send_all(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
#if defined(MSG_NOSIGNAL)
        ssize_t n = ::send(fd, p + sent, len - sent, MSG_NOSIGNAL);
#else
        ssize_t n = ::send(fd, p + sent, len - sent, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                if (::poll(&pfd, 1, 1000) >= 0) continue;
            }
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool send_all_v(int fd, const void* hdr, size_t hdr_len, const void* body, size_t body_len) {
    struct iovec iov[2];
    int iovcnt = 0;
    if (hdr && hdr_len > 0) {
        iov[iovcnt].iov_base = const_cast<void*>(hdr);
        iov[iovcnt].iov_len = hdr_len;
        ++iovcnt;
    }
    if (body && body_len > 0) {
        iov[iovcnt].iov_base = const_cast<void*>(body);
        iov[iovcnt].iov_len = body_len;
        ++iovcnt;
    }
    int idx = 0;
    while (idx < iovcnt) {
        struct msghdr msg{};
        msg.msg_iov = iov + idx;
        msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovcnt - idx);
#if defined(MSG_NOSIGNAL)
        ssize_t n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
#else
        ssize_t n = ::sendmsg(fd, &msg, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                if (::poll(&pfd, 1, 1000) >= 0) continue;
            }
            return false;
        }
        if (n == 0) return false;
        size_t rem = static_cast<size_t>(n);
        while (idx < iovcnt && rem > 0) {
            if (rem >= iov[idx].iov_len) {
                rem -= iov[idx].iov_len;
                ++idx;
            } else {
                iov[idx].iov_base = static_cast<uint8_t*>(iov[idx].iov_base) + rem;
                iov[idx].iov_len -= rem;
                rem = 0;
            }
        }
    }
    return true;
}

bool recv_exact_poll(int fd, void* dst, size_t len, const std::atomic<bool>& stop_flag) {
    auto* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < len) {
        if (stop_flag.load(std::memory_order_acquire)) return false;
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) continue;
        ssize_t n = ::recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

int bind_loopback_port(uint16_t requested_port, uint16_t* out_port, std::string* error) {
    auto try_bind = [&](uint16_t port) -> int {
        int fd = set_cloexec(::socket(AF_INET, SOCK_STREAM, 0));
        if (fd < 0) return -1;
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            return -1;
        }
        if (::listen(fd, 8) != 0) {
            ::close(fd);
            return -1;
        }
        struct sockaddr_in bound {};
        socklen_t blen = sizeof(bound);
        if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&bound), &blen) == 0 && out_port) {
            *out_port = ntohs(bound.sin_port);
        }
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        return fd;
    };

    if (requested_port != 0) {
        int fd = try_bind(requested_port);
        if (fd < 0 && error) {
            *error = "failed to bind 127.0.0.1:" + std::to_string(requested_port) + ": " +
                     std::strerror(errno);
        }
        return fd;
    }

    // Auto mode: prefer Android emulator odd ports 5555..5585 for zero-config adb discovery.
    for (uint16_t p = 5555; p <= 5585; p = static_cast<uint16_t>(p + 2)) {
        int fd = try_bind(p);
        if (fd >= 0) return fd;
    }
    // Fallback to any ephemeral loopback port.
    int fd = try_bind(0);
    if (fd < 0 && error) {
        *error = std::string("failed to bind ephemeral ADB loopback port: ") + std::strerror(errno);
    }
    return fd;
}

}  // namespace

struct AdbDeviceServer::Connection : public std::enable_shared_from_this<Connection> {
    struct Stream {
        uint32_t local_id = 0;
        uint32_t remote_id = 0;
        std::mutex mu;
        std::condition_variable cv;
        bool outbound_pending = false;
        bool outbound_opened = false;
        bool can_write = true;
        int64_t available_send_bytes = 0;
        bool remote_closed = false;
        bool local_closed = false;
        std::atomic<bool> cancelled{false};
        std::deque<uint8_t> rx;
        std::thread worker;
    };

    class StreamHandle final : public AdbStream {
    public:
        StreamHandle(std::shared_ptr<Connection> c, std::shared_ptr<Stream> s)
            : conn_(std::move(c)), stream_(std::move(s)) {}
        ~StreamHandle() override { close(); }

        bool write_all(const void* data, size_t len) override {
            return conn_->stream_write(stream_, data, len);
        }
        bool read_exact(void* dst, size_t len) override {
            return conn_->stream_read_exact(stream_, static_cast<uint8_t*>(dst), len);
        }
        size_t read_some(void* dst, size_t cap) override {
            return conn_->stream_read_some(stream_, static_cast<uint8_t*>(dst), cap);
        }
        void close() override {
            if (!closed_.exchange(true, std::memory_order_acq_rel)) {
                stream_->cancelled.store(true, std::memory_order_release);
                conn_->stream_finish(stream_);
                conn_->erase_stream(stream_->local_id);
            }
        }
        bool is_closed() const override {
            if (closed_.load(std::memory_order_acquire) ||
                stream_->cancelled.load(std::memory_order_acquire) ||
                conn_->stop_flag.load(std::memory_order_acquire)) {
                return true;
            }
            std::lock_guard<std::mutex> lock(stream_->mu);
            return stream_->remote_closed || stream_->local_closed;
        }

    private:
        std::shared_ptr<Connection> conn_;
        std::shared_ptr<Stream> stream_;
        std::atomic<bool> closed_{false};
    };

    AdbDeviceServer& owner;
    int sock_fd = -1;
    std::atomic<bool> stop_flag{false};
    std::atomic<bool> finished{false};
    std::atomic<uint32_t> protocol_version{kAdbVersion};
    std::atomic<uint32_t> max_payload{kMaxLocalPayload};
    std::atomic<bool> delayed_ack_enabled{false};

    std::mutex tx_mu;
    std::mutex streams_mu;
    uint32_t next_local_id = 1;
    std::unordered_map<uint32_t, std::shared_ptr<Stream>> streams;
    std::vector<std::shared_ptr<Stream>> closing_streams;
    std::thread reader_thread;

    Connection(AdbDeviceServer& o, int fd) : owner(o), sock_fd(fd) {}

    ~Connection() { shutdown(); }

    void shutdown() {
        stop_flag.store(true, std::memory_order_release);
        if (sock_fd >= 0) {
            ::shutdown(sock_fd, SHUT_RDWR);
        }
        if (reader_thread.joinable() && reader_thread.get_id() != std::this_thread::get_id()) {
            reader_thread.join();
        }
        close_all_streams();
        if (sock_fd >= 0) {
            ::close(sock_fd);
            sock_fd = -1;
        }
    }

    void close_all_streams() {
        std::vector<std::shared_ptr<Stream>> list;
        {
            std::lock_guard<std::mutex> lock(streams_mu);
            for (auto& [id, st] : streams) list.push_back(st);
            streams.clear();
            for (auto& st : closing_streams) list.push_back(st);
            closing_streams.clear();
        }
        for (auto& st : list) {
            st->cancelled.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(st->mu);
                st->remote_closed = true;
            }
            st->cv.notify_all();
        }
        for (auto& st : list) {
            if (st->worker.joinable() && st->worker.get_id() != std::this_thread::get_id()) {
                st->worker.join();
            }
        }
    }

    bool send_packet(uint32_t cmd, uint32_t arg0, uint32_t arg1, const void* data, size_t len) {
        AdbHeader hdr{};
        hdr.command = cmd;
        hdr.arg0 = arg0;
        hdr.arg1 = arg1;
        hdr.data_length = static_cast<uint32_t>(len);
        const uint32_t proto = protocol_version.load(std::memory_order_acquire);
        const bool need_checksum =
            (proto < kAdbVersion) || (cmd == kAdbCnxn) || (cmd == kAdbAuth);
        hdr.data_check = (need_checksum && data && len > 0)
                             ? compute_checksum(static_cast<const uint8_t*>(data), len)
                             : 0u;
        hdr.magic = cmd ^ 0xFFFFFFFFu;
        std::lock_guard<std::mutex> lock(tx_mu);
        if (sock_fd < 0 || stop_flag.load(std::memory_order_acquire)) return false;
        return send_all_v(sock_fd, &hdr, sizeof(hdr), data, len);
    }

    bool send_ready(uint32_t local_id, uint32_t remote_id, uint32_t ack_bytes) {
        if (delayed_ack_enabled.load(std::memory_order_acquire)) {
            uint8_t payload[4];
            write_u32_le(payload, ack_bytes);
            return send_packet(kAdbOkay, local_id, remote_id, payload, sizeof(payload));
        }
        return send_packet(kAdbOkay, local_id, remote_id, nullptr, 0);
    }

    bool stream_write(const std::shared_ptr<Stream>& st, const void* data, size_t len) {
        if (!data || len == 0) return true;
        const auto* p = static_cast<const uint8_t*>(data);
        size_t off = 0;
        const size_t chunk_cap =
            std::max<size_t>(4096u, max_payload.load(std::memory_order_acquire));
        const bool delayed_ack = delayed_ack_enabled.load(std::memory_order_acquire);
        while (off < len) {
            const size_t n = std::min(chunk_cap, len - off);
            {
                std::unique_lock<std::mutex> lock(st->mu);
                if (delayed_ack) {
                    st->cv.wait(lock, [&] {
                        return st->available_send_bytes > 0 || st->remote_closed ||
                               stop_flag.load(std::memory_order_acquire);
                    });
                    if (st->remote_closed || stop_flag.load(std::memory_order_acquire)) {
                        return false;
                    }
                    st->available_send_bytes -= static_cast<int64_t>(n);
                } else {
                    st->cv.wait(lock, [&] {
                        return st->can_write || st->remote_closed ||
                               stop_flag.load(std::memory_order_acquire);
                    });
                    if (st->remote_closed || stop_flag.load(std::memory_order_acquire)) {
                        return false;
                    }
                    st->can_write = false;
                }
            }
            if (!send_packet(kAdbWrte, st->local_id, st->remote_id, p + off, n)) {
                return false;
            }
            off += n;
        }
        return true;
    }

    bool stream_write_shell_v2(const std::shared_ptr<Stream>& st,
                               uint8_t packet_id,
                               const void* data,
                               size_t len) {
        const auto* p = static_cast<const uint8_t*>(data);
        const size_t max_body =
            std::max<size_t>(4096u, max_payload.load(std::memory_order_acquire)) - 5u;
        size_t off = 0;
        do {
            const size_t n = (len > off) ? std::min(max_body, len - off) : 0u;
            std::vector<uint8_t> pkt;
            pkt.reserve(5u + n);
            pkt.push_back(packet_id);
            put_u32_le(pkt, static_cast<uint32_t>(n));
            if (p && n > 0) pkt.insert(pkt.end(), p + off, p + off + n);
            if (!stream_write(st, pkt.data(), pkt.size())) return false;
            off += n;
        } while (off < len);
        return true;
    }

    void stream_finish(const std::shared_ptr<Stream>& st) {
        bool should_send_clse = false;
        const bool delayed_ack = delayed_ack_enabled.load(std::memory_order_acquire);
        {
            std::unique_lock<std::mutex> lock(st->mu);
            if (!delayed_ack) {
                // Wait briefly for in-flight WRTE OKAY so host processes all output before CLSE.
                st->cv.wait_for(lock, std::chrono::milliseconds(200), [&] {
                    return st->can_write || st->remote_closed ||
                           stop_flag.load(std::memory_order_acquire);
                });
            }
            if (!st->local_closed) {
                st->local_closed = true;
                should_send_clse = true;
            }
        }
        if (should_send_clse) {
            send_packet(kAdbClse, st->local_id, st->remote_id, nullptr, 0);
        }
    }

    bool stream_read_exact(const std::shared_ptr<Stream>& st, uint8_t* dst, size_t n) {
        size_t got = 0;
        while (got < n) {
            std::unique_lock<std::mutex> lock(st->mu);
            st->cv.wait(lock, [&] {
                return !st->rx.empty() || st->remote_closed ||
                       stop_flag.load(std::memory_order_acquire);
            });
            while (got < n && !st->rx.empty()) {
                dst[got++] = st->rx.front();
                st->rx.pop_front();
            }
            if (got < n && (st->remote_closed || stop_flag.load(std::memory_order_acquire))) {
                return false;
            }
        }
        return true;
    }

    size_t stream_read_some(const std::shared_ptr<Stream>& st, uint8_t* dst, size_t cap) {
        std::unique_lock<std::mutex> lock(st->mu);
        st->cv.wait(lock, [&] {
            return !st->rx.empty() || st->remote_closed ||
                   stop_flag.load(std::memory_order_acquire);
        });
        size_t n = 0;
        while (n < cap && !st->rx.empty()) {
            dst[n++] = st->rx.front();
            st->rx.pop_front();
        }
        return n;
    }

    void run_shell_v2_stream(const std::shared_ptr<Stream>& st,
                             const std::string& opts,
                             const std::string& cmd) {
        auto& engine = owner.shell_engine();
        const auto caller = shell::CallerIdentity::adb_shell(owner.config_.shell_env.package_name);
        const bool is_raw = (opts.find(",raw") != std::string::npos);
        const bool is_pty = !is_raw && (opts.find(",pty") != std::string::npos ||
                                        opts.find("TERM=") != std::string::npos);

        shell::ShellStreams streams;
        streams.cancelled = &st->cancelled;
        streams.write_stdout = [&](const char* d, size_t n) {
            stream_write_shell_v2(st, kShellV2Stdout, d, n);
        };
        streams.write_stderr = [&](const char* d, size_t n) {
            stream_write_shell_v2(st, kShellV2Stderr, d, n);
        };

        int exit_code = 0;
        if (!cmd.empty()) {
            exit_code = engine.execute(cmd, caller, streams);
        } else {
            shell::VirtualShellSession session(engine, caller, is_pty);
            streams.out(session.prompt());
            while (!st->cancelled.load(std::memory_order_acquire) &&
                   !stop_flag.load(std::memory_order_acquire)) {
                uint8_t hdr[5];
                if (!stream_read_exact(st, hdr, 5)) break;
                const uint8_t id = hdr[0];
                const uint32_t len = get_u32_le(hdr + 1);
                if (len > 4u * 1024u * 1024u) break;
                std::string body(len, '\0');
                if (len > 0 && !stream_read_exact(st, reinterpret_cast<uint8_t*>(body.data()), len)) {
                    break;
                }
                if (id == kShellV2Stdin) {
                    if (!session.feed_input(body.data(), body.size(), streams, &exit_code)) {
                        break;
                    }
                } else if (id == kShellV2CloseStdin) {
                    const char eof = '\x04';
                    if (!session.feed_input(&eof, 1, streams, &exit_code)) break;
                } else if (id == kShellV2WindowSize) {
                    // Window resize notification accepted without error.
                }
            }
        }
        const uint8_t ec_byte = static_cast<uint8_t>(exit_code & 0xFF);
        stream_write_shell_v2(st, kShellV2Exit, &ec_byte, 1);
        stream_finish(st);
    }

    void run_raw_shell_stream(const std::shared_ptr<Stream>& st,
                              const std::string& cmd,
                              bool interactive_prompt) {
        auto& engine = owner.shell_engine();
        const auto caller = shell::CallerIdentity::adb_shell(owner.config_.shell_env.package_name);
        shell::ShellStreams streams;
        streams.cancelled = &st->cancelled;
        streams.write_stdout = [&](const char* d, size_t n) { stream_write(st, d, n); };
        streams.write_stderr = [&](const char* d, size_t n) { stream_write(st, d, n); };

        if (!cmd.empty()) {
            (void)engine.execute(cmd, caller, streams);
        } else {
            shell::VirtualShellSession session(engine, caller, interactive_prompt);
            if (interactive_prompt) streams.out(session.prompt());
            uint8_t buf[1024];
            int ec = 0;
            while (!st->cancelled.load(std::memory_order_acquire) &&
                   !stop_flag.load(std::memory_order_acquire)) {
                size_t n = stream_read_some(st, buf, sizeof(buf));
                if (n == 0) break;
                if (!session.feed_input(reinterpret_cast<const char*>(buf), n, streams, &ec)) {
                    break;
                }
            }
        }
        stream_finish(st);
    }

    void run_sync_stream(const std::shared_ptr<Stream>& st) {
        auto& vfs = owner.shell_engine().vfs();
        const auto caller = shell::CallerIdentity::adb_shell(owner.config_.shell_env.package_name);

        auto send_fail = [&](const std::string& msg) {
            std::vector<uint8_t> pkt;
            put_u32_le(pkt, kSyncFail);
            put_u32_le(pkt, static_cast<uint32_t>(msg.size()));
            pkt.insert(pkt.end(), msg.begin(), msg.end());
            stream_write(st, pkt.data(), pkt.size());
        };
        auto send_okay = [&]() {
            std::vector<uint8_t> pkt;
            put_u32_le(pkt, kSyncOkay);
            put_u32_le(pkt, 0u);
            stream_write(st, pkt.data(), pkt.size());
        };

        while (!st->cancelled.load(std::memory_order_acquire) &&
               !stop_flag.load(std::memory_order_acquire)) {
            uint8_t req[8];
            if (!stream_read_exact(st, req, 8)) break;
            const uint32_t id = get_u32_le(req);
            const uint32_t arg = get_u32_le(req + 4);

            if (id == kSyncQuit) break;

            if (arg > 4096u) {
                send_fail("path too long");
                break;
            }
            std::string path_arg(arg, '\0');
            if (arg > 0 && !stream_read_exact(st, reinterpret_cast<uint8_t*>(path_arg.data()), arg)) {
                break;
            }

            if (id == kSyncStat) {
                shell::VfsEntry ent{};
                shell::VfsStatus vst = vfs.stat_path(path_arg, "/", caller, &ent);
                std::vector<uint8_t> pkt;
                put_u32_le(pkt, kSyncStat);
                if (vst == shell::VfsStatus::Ok) {
                    put_u32_le(pkt, ent.mode);
                    put_u32_le(pkt, static_cast<uint32_t>(std::min<uint64_t>(ent.size, 0xFFFFFFFFu)));
                    put_u32_le(pkt, static_cast<uint32_t>(ent.mtime));
                } else {
                    put_u32_le(pkt, 0u);
                    put_u32_le(pkt, 0u);
                    put_u32_le(pkt, 0u);
                }
                if (!stream_write(st, pkt.data(), pkt.size())) break;
            } else if (id == kSyncList) {
                std::vector<shell::VfsEntry> entries;
                if (vfs.list_dir(path_arg, "/", caller, &entries) == shell::VfsStatus::Ok) {
                    for (const auto& e : entries) {
                        std::vector<uint8_t> pkt;
                        put_u32_le(pkt, kSyncDent);
                        put_u32_le(pkt, e.mode);
                        put_u32_le(pkt, static_cast<uint32_t>(std::min<uint64_t>(e.size, 0xFFFFFFFFu)));
                        put_u32_le(pkt, static_cast<uint32_t>(e.mtime));
                        put_u32_le(pkt, static_cast<uint32_t>(e.name.size()));
                        pkt.insert(pkt.end(), e.name.begin(), e.name.end());
                        if (!stream_write(st, pkt.data(), pkt.size())) break;
                    }
                }
                std::vector<uint8_t> done;
                put_u32_le(done, kSyncDone);
                for (int k = 0; k < 4; ++k) put_u32_le(done, 0u);
                if (!stream_write(st, done.data(), done.size())) break;
            } else if (id == kSyncSend) {
                // Format: "<path>,<mode>"
                std::string dest_path = path_arg;
                uint32_t mode = 0644u;
                size_t comma = path_arg.rfind(',');
                if (comma != std::string::npos) {
                    dest_path = path_arg.substr(0, comma);
                    mode = static_cast<uint32_t>(std::strtoul(path_arg.c_str() + comma + 1, nullptr, 10));
                }
                std::vector<uint8_t> payload;
                bool ok = true;
                while (true) {
                    uint8_t chdr[8];
                    if (!stream_read_exact(st, chdr, 8)) { ok = false; break; }
                    const uint32_t cid = get_u32_le(chdr);
                    const uint32_t clen = get_u32_le(chdr + 4);
                    if (cid == kSyncDone) break;
                    if (cid != kSyncData || payload.size() + clen > kMaxSyncFileBytes) {
                        send_fail("invalid SEND chunk or file too large");
                        ok = false;
                        break;
                    }
                    const size_t prev = payload.size();
                    payload.resize(prev + clen);
                    if (clen > 0 && !stream_read_exact(st, payload.data() + prev, clen)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) break;
                shell::VfsStatus vst = vfs.write_file(
                    dest_path, "/", caller, payload.data(), payload.size(), false, mode, true);
                if (vst == shell::VfsStatus::Ok) {
                    send_okay();
                } else {
                    send_fail(shell::VirtualFs::status_message(vst));
                }
            } else if (id == kSyncRecv) {
                std::string bytes;
                shell::VfsStatus vst = vfs.read_file(path_arg, "/", caller, &bytes);
                if (vst != shell::VfsStatus::Ok) {
                    send_fail(shell::VirtualFs::status_message(vst));
                    continue;
                }
                constexpr size_t kSyncChunk = 64u * 1024u;
                size_t off = 0;
                bool ok = true;
                while (off < bytes.size()) {
                    const size_t n = std::min(kSyncChunk, bytes.size() - off);
                    std::vector<uint8_t> pkt;
                    pkt.reserve(8u + n);
                    put_u32_le(pkt, kSyncData);
                    put_u32_le(pkt, static_cast<uint32_t>(n));
                    pkt.insert(pkt.end(), bytes.begin() + static_cast<std::ptrdiff_t>(off),
                               bytes.begin() + static_cast<std::ptrdiff_t>(off + n));
                    if (!stream_write(st, pkt.data(), pkt.size())) { ok = false; break; }
                    off += n;
                }
                if (!ok) break;
                std::vector<uint8_t> done;
                put_u32_le(done, kSyncDone);
                put_u32_le(done, 0u);
                if (!stream_write(st, done.data(), done.size())) break;
            } else {
                send_fail("unsupported sync command");
                break;
            }
        }
        stream_finish(st);
    }

    void run_framebuffer_stream(const std::shared_ptr<Stream>& st) {
        if (auto* backend = owner.config_.shell_env.backend) {
            runtime::SnapshotResult snap;
            std::string err;
            if (backend->snapshot(&snap, &err, true, false) == ARTLET_OK && snap.shm_owner.valid()) {
                const uint32_t w = snap.meta.buffer.width;
                const uint32_t h = snap.meta.buffer.height;
                const uint32_t size = w * h * 4u;
                std::vector<uint8_t> hdr;
                hdr.reserve(52);
                put_u32_le(hdr, 2u);     // version = 2
                put_u32_le(hdr, 32u);    // bpp
                put_u32_le(hdr, 0u);     // colorSpace
                put_u32_le(hdr, size);   // size
                put_u32_le(hdr, w);      // width
                put_u32_le(hdr, h);      // height
                put_u32_le(hdr, 0u);     // red_offset
                put_u32_le(hdr, 8u);     // red_length
                put_u32_le(hdr, 16u);    // blue_offset
                put_u32_le(hdr, 8u);     // blue_length
                put_u32_le(hdr, 8u);     // green_offset
                put_u32_le(hdr, 8u);     // green_length
                put_u32_le(hdr, 24u);    // alpha_offset
                put_u32_le(hdr, 8u);     // alpha_length
                if (stream_write(st, hdr.data(), hdr.size())) {
                    const uint32_t row_bytes = w * 4u;
                    if (snap.meta.buffer.stride == row_bytes) {
                        stream_write(st, snap.shm_owner.data(), size);
                    } else {
                        for (uint32_t y = 0; y < h; ++y) {
                            if (!stream_write(st, snap.shm_owner.data() + static_cast<size_t>(y) * snap.meta.buffer.stride,
                                              row_bytes)) {
                                break;
                            }
                        }
                    }
                }
            }
        }
        stream_finish(st);
    }

    void run_tcp_forward_stream(const std::shared_ptr<Stream>& st, uint16_t target_port) {
        int fd = set_cloexec(::socket(AF_INET, SOCK_STREAM, 0));
        if (fd < 0) {
            stream_finish(st);
            return;
        }
        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(target_port);
        if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            stream_finish(st);
            return;
        }

        // Pump host->target on a helper thread, target->host on this worker thread.
        std::thread tx_pump([this, st, fd]() {
            uint8_t buf[16384];
            while (!st->cancelled.load(std::memory_order_acquire) &&
                   !stop_flag.load(std::memory_order_acquire)) {
                size_t n = stream_read_some(st, buf, sizeof(buf));
                if (n == 0) break;
                if (!send_all(fd, buf, n)) break;
            }
            ::shutdown(fd, SHUT_WR);
        });

        uint8_t buf[16384];
        while (!st->cancelled.load(std::memory_order_acquire) &&
               !stop_flag.load(std::memory_order_acquire)) {
            struct pollfd pfd {};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, 100);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) continue;
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (!stream_write(st, buf, static_cast<size_t>(n))) break;
        }
        st->cancelled.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(st->mu);
            st->remote_closed = true;
        }
        st->cv.notify_all();
        ::shutdown(fd, SHUT_RDWR);
        if (tx_pump.joinable()) tx_pump.join();
        ::close(fd);
        stream_finish(st);
    }

    void erase_stream(uint32_t local_id) {
        std::lock_guard<std::mutex> lock(streams_mu);
        streams.erase(local_id);
    }

    std::shared_ptr<AdbStream> open_outbound_stream(const std::string& remote_dest, int timeout_ms) {
        if (stop_flag.load(std::memory_order_acquire)) return nullptr;
        auto st = std::make_shared<Stream>();
        st->outbound_pending = true;
        st->can_write = false;
        st->available_send_bytes = 0;
        {
            std::lock_guard<std::mutex> lock(streams_mu);
            st->local_id = next_local_id++;
            streams.emplace(st->local_id, st);
        }

        // ADB A_OPEN destination string is NUL-terminated.
        // When delayed_ack is negotiated, arg1 carries our initial receive window.
        std::string payload = remote_dest;
        payload.push_back('\0');
        const uint32_t open_arg1 =
            delayed_ack_enabled.load(std::memory_order_acquire) ? kInitialDelayedAckBytes : 0u;
        if (!send_packet(kAdbOpen, st->local_id, open_arg1, payload.data(), payload.size())) {
            erase_stream(st->local_id);
            return nullptr;
        }

        {
            std::unique_lock<std::mutex> lock(st->mu);
            const bool done = st->cv.wait_for(
                lock, std::chrono::milliseconds(std::max(100, timeout_ms)), [&] {
                    return !st->outbound_pending || st->remote_closed ||
                           stop_flag.load(std::memory_order_acquire);
                });
            if (!done || !st->outbound_opened || st->remote_closed) {
                st->local_closed = true;
                erase_stream(st->local_id);
                return nullptr;
            }
        }
        return std::make_shared<StreamHandle>(shared_from_this(), st);
    }

    void run_reverse_service(const std::shared_ptr<Stream>& st, const std::string& cmd) {
        auto send_okay = [&]() { stream_write(st, "OKAY", 4); };
        auto send_fail = [&](const std::string& msg) {
            char hex[8];
            std::snprintf(hex, sizeof(hex), "%04x", static_cast<unsigned>(msg.size()));
            const std::string pkt = std::string("FAIL") + hex + msg;
            stream_write(st, pkt.data(), pkt.size());
        };
        auto send_proto = [&](const std::string& s) {
            char hex[8];
            std::snprintf(hex, sizeof(hex), "%04x", static_cast<unsigned>(s.size()));
            const std::string pkt = std::string(hex) + s;
            stream_write(st, pkt.data(), pkt.size());
        };

        if (cmd == "list-forward") {
            send_proto(owner.format_reverse_rules());
        } else if (cmd == "killforward-all") {
            owner.remove_all_reverse_rules(this);
            send_okay();
        } else if (cmd.rfind("killforward:", 0) == 0) {
            const std::string local_spec = cmd.substr(12);
            if (local_spec.empty() || !owner.remove_reverse_rule(local_spec)) {
                send_fail("listener '" + local_spec + "' not found");
            } else {
                send_okay();
            }
        } else if (cmd.rfind("forward:", 0) == 0) {
            std::string spec = cmd.substr(8);
            bool norebind = false;
            if (spec.rfind("norebind:", 0) == 0) {
                norebind = true;
                spec = spec.substr(9);
            }
            const size_t semi = spec.find(';');
            if (semi == std::string::npos || semi == 0 || semi + 1 >= spec.size()) {
                send_fail("bad forward: " + spec);
            } else {
                const std::string local_spec = spec.substr(0, semi);
                const std::string remote_spec = spec.substr(semi + 1);
                std::string err;
                if (!owner.add_reverse_rule(shared_from_this(), local_spec, remote_spec, norebind, &err)) {
                    send_fail(err.empty() ? "cannot bind listener" : err);
                } else {
                    send_okay();
                }
            }
        } else {
            send_fail("not a reverse forwarding command");
        }
        stream_finish(st);
    }

    void handle_open(uint32_t remote_id, uint32_t open_arg1, std::string dest) {
        while (!dest.empty() && dest.back() == '\0') dest.pop_back();
        const bool delayed_ack = delayed_ack_enabled.load(std::memory_order_acquire);
        if (delayed_ack != (open_arg1 != 0u)) {
            send_packet(kAdbClse, 0u, remote_id, nullptr, 0);
            return;
        }

        enum class ServiceKind {
            Unsupported,
            ShellV2,
            ShellV1,
            Exec,
            Sync,
            Framebuffer,
            Tcp,
            Reverse,
            LocalAbstract,
        };
        ServiceKind kind = ServiceKind::Unsupported;
        std::string opts;
        std::string cmd;
        uint16_t tcp_port = 0;
        LocalAbstractAcceptCb localabstract_cb;

        if (dest == "sync:") {
            kind = ServiceKind::Sync;
        } else if (dest == "framebuffer:") {
            kind = ServiceKind::Framebuffer;
        } else if (dest.rfind("shell,v2", 0) == 0) {
            size_t colon = dest.find(':');
            if (colon != std::string::npos) {
                kind = ServiceKind::ShellV2;
                opts = dest.substr(0, colon);
                cmd = dest.substr(colon + 1);
            }
        } else if (dest.rfind("shell:", 0) == 0) {
            kind = ServiceKind::ShellV1;
            cmd = dest.substr(6);
        } else if (dest.rfind("exec:", 0) == 0) {
            kind = ServiceKind::Exec;
            cmd = dest.substr(5);
        } else if (dest.rfind("reverse:", 0) == 0) {
            kind = ServiceKind::Reverse;
            cmd = dest.substr(8);
        } else if (dest.rfind("localabstract:", 0) == 0) {
            const std::string name = dest.substr(14);
            localabstract_cb = owner.find_localabstract_listener(name);
            if (localabstract_cb) {
                kind = ServiceKind::LocalAbstract;
            }
        } else if (dest.rfind("tcp:", 0) == 0) {
            long p = std::strtol(dest.c_str() + 4, nullptr, 10);
            if (p > 0 && p <= 65535) {
                kind = ServiceKind::Tcp;
                tcp_port = static_cast<uint16_t>(p);
            }
        }

        if (kind == ServiceKind::Unsupported) {
            send_packet(kAdbClse, 0u, remote_id, nullptr, 0);
            return;
        }

        auto st = std::make_shared<Stream>();
        st->remote_id = remote_id;
        if (delayed_ack) {
            st->available_send_bytes = static_cast<int64_t>(open_arg1);
        }
        {
            std::lock_guard<std::mutex> lock(streams_mu);
            st->local_id = next_local_id++;
            streams.emplace(st->local_id, st);
        }
        if (!send_ready(st->local_id, st->remote_id, kInitialDelayedAckBytes)) {
            return;
        }

        if (kind == ServiceKind::LocalAbstract) {
            auto handle = std::make_shared<StreamHandle>(shared_from_this(), st);
            localabstract_cb(std::move(handle));
            return;
        }

        auto self = shared_from_this();
        st->worker = std::thread([self, st, kind, opts = std::move(opts), cmd = std::move(cmd), tcp_port]() {
            switch (kind) {
                case ServiceKind::ShellV2:
                    self->run_shell_v2_stream(st, opts, cmd);
                    break;
                case ServiceKind::ShellV1:
                    self->run_raw_shell_stream(st, cmd, cmd.empty());
                    break;
                case ServiceKind::Exec:
                    self->run_raw_shell_stream(st, cmd, false);
                    break;
                case ServiceKind::Sync:
                    self->run_sync_stream(st);
                    break;
                case ServiceKind::Framebuffer:
                    self->run_framebuffer_stream(st);
                    break;
                case ServiceKind::Tcp:
                    self->run_tcp_forward_stream(st, tcp_port);
                    break;
                case ServiceKind::Reverse:
                    self->run_reverse_service(st, cmd);
                    break;
                case ServiceKind::LocalAbstract:
                case ServiceKind::Unsupported:
                    break;
            }
        });
    }

    void run_reader() {
        while (!stop_flag.load(std::memory_order_acquire)) {
            AdbHeader hdr{};
            if (!recv_exact_poll(sock_fd, &hdr, sizeof(hdr), stop_flag)) break;
            if ((hdr.command ^ 0xFFFFFFFFu) != hdr.magic) break;
            if (hdr.data_length > 2u * 1024u * 1024u) break;

            std::vector<uint8_t> payload(hdr.data_length);
            if (hdr.data_length > 0 &&
                !recv_exact_poll(sock_fd, payload.data(), payload.size(), stop_flag)) {
                break;
            }

            if (hdr.command == kAdbCnxn) {
                const uint32_t proto = std::min(std::max(hdr.arg0, kAdbVersionMin), kAdbVersion);
                const uint32_t mp = std::clamp(hdr.arg1, 4096u, kMaxLocalPayload);
                protocol_version.store(proto, std::memory_order_release);
                max_payload.store(mp, std::memory_order_release);
                const std::string_view peer_banner(
                    reinterpret_cast<const char*>(payload.data()), payload.size());
                delayed_ack_enabled.store(banner_has_feature(peer_banner, "delayed_ack"),
                                          std::memory_order_release);
                const std::string banner =
                    "device::ro.product.name=artlet;ro.product.model=Artlet;"
                    "ro.product.device=artlet;features=shell_v2,cmd,fixed_push_mkdir,delayed_ack";
                send_packet(kAdbCnxn, proto, mp, banner.data(), banner.size());
            } else if (hdr.command == kAdbAuth) {
                // Loopback-only connection: reply directly with CNXN banner.
                const std::string banner =
                    "device::ro.product.name=artlet;ro.product.model=Artlet;"
                    "ro.product.device=artlet;features=shell_v2,cmd,fixed_push_mkdir,delayed_ack";
                send_packet(kAdbCnxn,
                            protocol_version.load(std::memory_order_acquire),
                            max_payload.load(std::memory_order_acquire),
                            banner.data(),
                            banner.size());
            } else if (hdr.command == kAdbOpen) {
                std::string dest(reinterpret_cast<const char*>(payload.data()), payload.size());
                handle_open(hdr.arg0, hdr.arg1, std::move(dest));
            } else if (hdr.command == kAdbOkay) {
                std::shared_ptr<Stream> st;
                {
                    std::lock_guard<std::mutex> lock(streams_mu);
                    auto it = streams.find(hdr.arg1);
                    if (it != streams.end()) st = it->second;
                }
                if (st) {
                    const bool delayed_ack = delayed_ack_enabled.load(std::memory_order_acquire);
                    {
                        std::lock_guard<std::mutex> lock(st->mu);
                        if (st->outbound_pending) {
                            st->remote_id = hdr.arg0;
                            st->outbound_pending = false;
                            st->outbound_opened = true;
                        }
                        if (delayed_ack) {
                            if (payload.size() == 4u) {
                                const int32_t acked = static_cast<int32_t>(get_u32_le(payload.data()));
                                st->available_send_bytes += static_cast<int64_t>(acked);
                            }
                        } else {
                            st->can_write = true;
                        }
                    }
                    st->cv.notify_all();
                }
            } else if (hdr.command == kAdbWrte) {
                std::shared_ptr<Stream> st;
                {
                    std::lock_guard<std::mutex> lock(streams_mu);
                    auto it = streams.find(hdr.arg1);
                    if (it != streams.end()) st = it->second;
                }
                if (st) {
                    {
                        std::lock_guard<std::mutex> lock(st->mu);
                        st->rx.insert(st->rx.end(), payload.begin(), payload.end());
                    }
                    st->cv.notify_all();
                    send_ready(st->local_id, st->remote_id, static_cast<uint32_t>(payload.size()));
                } else {
                    send_packet(kAdbClse, hdr.arg1, hdr.arg0, nullptr, 0);
                }
            } else if (hdr.command == kAdbClse) {
                std::shared_ptr<Stream> st;
                {
                    std::lock_guard<std::mutex> lock(streams_mu);
                    auto it = streams.find(hdr.arg1);
                    if (it != streams.end()) {
                        st = it->second;
                        streams.erase(it);
                    }
                }
                if (st) {
                    st->cancelled.store(true, std::memory_order_release);
                    bool need_reply = false;
                    {
                        std::lock_guard<std::mutex> lock(st->mu);
                        st->outbound_pending = false;
                        st->remote_closed = true;
                        if (!st->local_closed && st->remote_id != 0) {
                            st->local_closed = true;
                            need_reply = true;
                        }
                    }
                    st->cv.notify_all();
                    if (need_reply) {
                        send_packet(kAdbClse, st->local_id, st->remote_id, nullptr, 0);
                    }
                    std::lock_guard<std::mutex> lock(streams_mu);
                    closing_streams.push_back(std::move(st));
                }
            } else if (hdr.command == kAdbSync) {
                // Ignore transport SYNC pings cleanly.
            }
        }
        owner.remove_all_reverse_rules(this);
        close_all_streams();
        finished.store(true, std::memory_order_release);
    }
};

AdbDeviceServer::~AdbDeviceServer() {
    stop();
}

bool AdbDeviceServer::start(const AdbServerConfig& config, std::string* error) {
    if (running_.load(std::memory_order_acquire)) return true;
    config_ = config;
    uint16_t actual_port = 0;
    int fd = bind_loopback_port(config.port, &actual_port, error);
    if (fd < 0) return false;
    listen_fd_ = fd;
    bound_port_ = actual_port;
    running_.store(true, std::memory_order_release);

    if (config_.notify_local_adb_server && (bound_port_ % 2 == 1) &&
        bound_port_ >= 5555 && bound_port_ <= 5585) {
        start_async_host_notify(bound_port_);
    }
    return true;
}

void AdbDeviceServer::start_async_host_notify(uint16_t port) {
    if (notify_thread_.joinable()) notify_thread_.join();
    notify_thread_ = std::thread([port]() {
        int fd = set_cloexec(::socket(AF_INET, SOCK_STREAM, 0));
        if (fd < 0) return;
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(5037);
        int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
        if (rc < 0 && errno != EINPROGRESS) {
            ::close(fd);
            return;
        }
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        if (::poll(&pfd, 1, 250) <= 0) {
            ::close(fd);
            return;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            ::close(fd);
            return;
        }
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags);
        const std::string body = "host:emulator:" + std::to_string(port);
        char hex[8];
        std::snprintf(hex, sizeof(hex), "%04x", static_cast<unsigned>(body.size()));
        const std::string msg = std::string(hex) + body;
        (void)send_all(fd, msg.data(), msg.size());
        ::close(fd);
    });
}

void AdbDeviceServer::stop() {
    running_.store(false, std::memory_order_release);
    if (notify_thread_.joinable()) {
        notify_thread_.join();
    }
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    std::vector<std::shared_ptr<Connection>> to_close;
    {
        std::lock_guard<std::mutex> lock(conns_mu_);
        to_close.swap(connections_);
    }
    for (auto& c : to_close) {
        c->shutdown();
    }
    bound_port_ = 0;
}

void AdbDeviceServer::reap_finished_connections_locked() {
    auto it = connections_.begin();
    while (it != connections_.end()) {
        if ((*it)->finished.load(std::memory_order_acquire)) {
            (*it)->shutdown();
            it = connections_.erase(it);
        } else {
            ++it;
        }
    }
}

void AdbDeviceServer::on_listen_readable() {
    if (!running_.load(std::memory_order_acquire) || listen_fd_ < 0) return;
    while (true) {
        int cfd = set_cloexec(::accept(listen_fd_, nullptr, nullptr));
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        // BSD/macOS inherits O_NONBLOCK from the listening socket on accept();
        // clear it explicitly so blocking sendmsg() never fails with EAGAIN on 1 MiB frames.
        int cflags = ::fcntl(cfd, F_GETFL, 0);
        if (cflags >= 0 && (cflags & O_NONBLOCK)) {
            ::fcntl(cfd, F_SETFL, cflags & ~O_NONBLOCK);
        }
        int one = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#if defined(SO_NOSIGPIPE)
        ::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        auto conn = std::make_shared<Connection>(*this, cfd);
        {
            std::lock_guard<std::mutex> lock(conns_mu_);
            reap_finished_connections_locked();
            connections_.push_back(conn);
        }
        conn->reader_thread = std::thread([conn]() { conn->run_reader(); });
    }
}

shell::VirtualShellEngine& AdbDeviceServer::shell_engine() {
    std::lock_guard<std::mutex> lock(engine_mu_);
    if (config_.use_shared_host) {
        auto& eng = shell::VirtualShellHost::instance().engine();
        if (!eng.config().scrcpy_handler) {
            eng.set_scrcpy_handler([this](const std::vector<std::string>& argv,
                                          const shell::ShellStreams& streams) {
                return run_scrcpy_server_session(*this, config_.shell_env, argv, streams);
            });
        }
        return eng;
    }
    if (!shell_engine_) {
        shell::ShellEnvConfig cfg = config_.shell_env;
        if (!cfg.scrcpy_handler) {
            cfg.scrcpy_handler = [this](const std::vector<std::string>& argv,
                                        const shell::ShellStreams& streams) {
                return run_scrcpy_server_session(*this, config_.shell_env, argv, streams);
            };
        }
        shell_engine_ = std::make_unique<shell::VirtualShellEngine>(std::move(cfg));
    }
    return *shell_engine_;
}

bool AdbDeviceServer::register_localabstract_listener(const std::string& name,
                                                      LocalAbstractAcceptCb cb) {
    if (name.empty() || !cb) return false;
    std::lock_guard<std::mutex> lock(routes_mu_);
    localabstract_listeners_[name] = std::move(cb);
    return true;
}

void AdbDeviceServer::unregister_localabstract_listener(const std::string& name) {
    std::lock_guard<std::mutex> lock(routes_mu_);
    localabstract_listeners_.erase(name);
}

AdbDeviceServer::LocalAbstractAcceptCb AdbDeviceServer::find_localabstract_listener(
    const std::string& name) {
    std::lock_guard<std::mutex> lock(routes_mu_);
    auto it = localabstract_listeners_.find(name);
    return it != localabstract_listeners_.end() ? it->second : LocalAbstractAcceptCb{};
}

bool AdbDeviceServer::add_reverse_rule(const std::shared_ptr<Connection>& conn,
                                       const std::string& local_spec,
                                       const std::string& remote_spec,
                                       bool norebind,
                                       std::string* error) {
    std::lock_guard<std::mutex> lock(routes_mu_);
    if (norebind && reverse_rules_.count(local_spec) != 0) {
        if (error) *error = "cannot rebind existing socket";
        return false;
    }
    ReverseRule rule;
    rule.conn = conn;
    rule.local_spec = local_spec;
    rule.remote_spec = remote_spec;
    reverse_rules_[local_spec] = std::move(rule);
    return true;
}

bool AdbDeviceServer::remove_reverse_rule(const std::string& local_spec) {
    std::lock_guard<std::mutex> lock(routes_mu_);
    return reverse_rules_.erase(local_spec) > 0;
}

void AdbDeviceServer::remove_all_reverse_rules(const Connection* only_for_conn) {
    std::lock_guard<std::mutex> lock(routes_mu_);
    if (!only_for_conn) {
        reverse_rules_.clear();
        return;
    }
    for (auto it = reverse_rules_.begin(); it != reverse_rules_.end();) {
        auto c = it->second.conn.lock();
        if (!c || c.get() == only_for_conn) {
            it = reverse_rules_.erase(it);
        } else {
            ++it;
        }
    }
}

std::string AdbDeviceServer::format_reverse_rules() const {
    std::lock_guard<std::mutex> lock(routes_mu_);
    std::string out;
    for (const auto& [k, r] : reverse_rules_) {
        out += "(reverse) " + r.local_spec + " " + r.remote_spec + "\n";
    }
    return out;
}

std::shared_ptr<AdbStream> AdbDeviceServer::open_reverse_stream(const std::string& local_spec,
                                                                int timeout_ms) {
    std::shared_ptr<Connection> conn;
    std::string remote_spec;
    {
        std::lock_guard<std::mutex> lock(routes_mu_);
        auto it = reverse_rules_.find(local_spec);
        if (it == reverse_rules_.end()) return nullptr;
        conn = it->second.conn.lock();
        remote_spec = it->second.remote_spec;
    }
    if (!conn) return nullptr;
    return conn->open_outbound_stream(remote_spec, timeout_ms);
}

}  // namespace artlet::adb
