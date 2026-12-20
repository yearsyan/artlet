#include "agent/control_server.hpp"
#include "platform/app_paths.hpp"
#include "platform/documents.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace artlet::agent {

namespace {

constexpr uint32_t kMaxPayloadBytes = 16u * 1024u * 1024u;

#if defined(__APPLE__)
// Darwin lacks SOCK_CLOEXEC, accept4 and MSG_CMSG_CLOEXEC. Never hand a
// descriptor to the caller if its close-on-exec flag could not be set.
int close_on_exec(int fd) {
    if (fd >= 0 && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        int saved = errno;
        ::close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

constexpr int kReceiveFlags = 0;
int create_socket() { return close_on_exec(::socket(AF_UNIX, SOCK_STREAM, 0)); }
int accept_client(int fd) { return close_on_exec(::accept(fd, nullptr, nullptr)); }
#else
constexpr int kReceiveFlags = MSG_CMSG_CLOEXEC;
int create_socket() { return ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); }
int accept_client(int fd) { return ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC); }
#endif

bool send_frame(int sock_fd, const std::string& json_payload, int attach_fd, std::string* error) {
    uint32_t len = static_cast<uint32_t>(json_payload.size());
    std::vector<uint8_t> buf(4u + len);
    buf[0] = static_cast<uint8_t>((len >> 24) & 0xFFu);
    buf[1] = static_cast<uint8_t>((len >> 16) & 0xFFu);
    buf[2] = static_cast<uint8_t>((len >> 8) & 0xFFu);
    buf[3] = static_cast<uint8_t>(len & 0xFFu);
    if (len > 0) {
        std::memcpy(buf.data() + 4, json_payload.data(), len);
    }

    size_t sent = 0;
    bool fd_sent = (attach_fd < 0);
    while (sent < buf.size()) {
        struct msghdr msg {};
        struct iovec iov {};
        iov.iov_base = buf.data() + sent;
        iov.iov_len = buf.size() - sent;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        alignas(struct cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int))];
        if (!fd_sent) {
            std::memset(cmsg_buf, 0, sizeof(cmsg_buf));
            msg.msg_control = cmsg_buf;
            msg.msg_controllen = sizeof(cmsg_buf);
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(cmsg), &attach_fd, sizeof(int));
        }

        ssize_t n = ::sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (error) *error = std::string("sendmsg failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            if (error) *error = "peer closed socket during send";
            return false;
        }
        sent += static_cast<size_t>(n);
        fd_sent = true;
    }
    return true;
}

bool recv_exact(int sock_fd, uint8_t* dst, size_t count, int* out_fd, std::string* error) {
    size_t got = 0;
    while (got < count) {
        struct msghdr msg {};
        struct iovec iov {};
        iov.iov_base = dst + got;
        iov.iov_len = count - got;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        alignas(struct cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int))];
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);

        ssize_t n = ::recvmsg(sock_fd, &msg, kReceiveFlags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (error) *error = std::string("recvmsg failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            if (error) *error = "peer closed socket during recv";
            return false;
        }
        for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
                int received_fd = -1;
                std::memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(int));
                if (out_fd && *out_fd < 0) {
#if defined(__APPLE__)
                    if (close_on_exec(received_fd) < 0) {
                        if (error) *error = std::string("fcntl(FD_CLOEXEC): ") + std::strerror(errno);
                        return false;
                    }
#endif
                    *out_fd = received_fd;
                } else if (received_fd >= 0) {
                    ::close(received_fd);
                }
            }
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool recv_frame(int sock_fd, std::string* out_json, int* out_fd, std::string* error) {
    if (out_fd) *out_fd = -1;
    uint8_t hdr[4] = {};
    if (!recv_exact(sock_fd, hdr, 4, out_fd, error)) {
        return false;
    }
    uint32_t len = (static_cast<uint32_t>(hdr[0]) << 24) |
                   (static_cast<uint32_t>(hdr[1]) << 16) |
                   (static_cast<uint32_t>(hdr[2]) << 8) |
                   static_cast<uint32_t>(hdr[3]);
    if (len > kMaxPayloadBytes) {
        if (error) *error = "RPC frame exceeds maximum allowed size";
        return false;
    }
    std::string payload(len, '\0');
    if (len > 0 && !recv_exact(sock_fd, reinterpret_cast<uint8_t*>(payload.data()), len, out_fd, error)) {
        return false;
    }
    *out_json = std::move(payload);
    return true;
}

json::Value make_ok(const json::Value& id, json::Value result) {
    json::Value::Object obj;
    obj["jsonrpc"] = "2.0";
    obj["id"] = id;
    obj["result"] = std::move(result);
    return json::Value(std::move(obj));
}

json::Value make_err(const json::Value& id, int code, const std::string& message) {
    json::Value::Object err;
    err["code"] = code;
    err["message"] = message;
    json::Value::Object obj;
    obj["jsonrpc"] = "2.0";
    obj["id"] = id;
    obj["error"] = json::Value(std::move(err));
    return json::Value(std::move(obj));
}

artlet_idle_mode_t parse_idle_mode(const std::string& s) {
    if (s == "main") return ARTLET_IDLE_MAIN;
    if (s == "frame") return ARTLET_IDLE_FRAME;
    if (s == "test") return ARTLET_IDLE_TEST;
    if (s == "stable") return ARTLET_IDLE_STABLE;
    return ARTLET_IDLE_UI;
}

}  // namespace

ControlServer::ControlServer(std::filesystem::path socket_path, runtime::IRuntimeBackend& backend)
    : socket_path_(std::move(socket_path)), backend_(backend) {}

ControlServer::~ControlServer() {
    stop();
}

bool ControlServer::start(std::string* error) {
    if (running_.load()) return true;

    struct sockaddr_un addr {};
    const std::string path_str = socket_path_.string();
    if (path_str.size() >= sizeof(addr.sun_path)) {
        if (error) *error = "Unix socket path too long: " + path_str;
        return false;
    }

    ::unlink(path_str.c_str());

    int fd = create_socket();
    if (fd < 0) {
        if (error) *error = std::string("socket(AF_UNIX) failed: ") + std::strerror(errno);
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path_str.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) *error = std::string("bind(") + path_str + ") failed: " + std::strerror(errno);
        ::close(fd);
        return false;
    }

    if (::listen(fd, 16) != 0) {
        if (error) *error = std::string("listen failed: ") + std::strerror(errno);
        ::close(fd);
        ::unlink(path_str.c_str());
        return false;
    }

    listen_fd_ = fd;
    running_.store(true, std::memory_order_release);
    stop_requested_.store(false, std::memory_order_release);
    server_thread_ = std::thread(&ControlServer::serve_loop, this);
    return true;
}

void ControlServer::stop() {
    bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (was_running && server_thread_.joinable()) {
        server_thread_.join();
    }
    if (!socket_path_.empty()) {
        ::unlink(socket_path_.c_str());
    }
}

void ControlServer::set_aux_listener(int fd, std::function<void()> on_readable) {
    aux_listen_fd_ = fd;
    aux_on_readable_ = std::move(on_readable);
}

void ControlServer::serve_loop() {
    while (running_.load(std::memory_order_acquire)) {
        struct pollfd pfds[2]{};
        nfds_t nfds = 1;
        pfds[0].fd = listen_fd_;
        pfds[0].events = POLLIN;
        if (aux_listen_fd_ >= 0) {
            pfds[1].fd = aux_listen_fd_;
            pfds[1].events = POLLIN;
            nfds = 2;
        }
        int pr = ::poll(pfds, nfds, 50);
        if (pr <= 0) continue;

        if (nfds == 2 && (pfds[1].revents & POLLIN) != 0 && aux_on_readable_) {
            aux_on_readable_();
        }
        if ((pfds[0].revents & POLLIN) != 0) {
            int client_fd = accept_client(listen_fd_);
            if (client_fd < 0) {
                if (errno == EINTR) continue;
                if (!running_.load(std::memory_order_acquire)) break;
                continue;
            }
            // The guest shares our PID. Only an external host client may send
            // control requests (including picker grants).
#ifdef __APPLE__
            pid_t peer = 0;
            socklen_t size = sizeof(peer);
            const bool external =
                !::getsockopt(client_fd, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) &&
                peer != getpid();
#else
            struct ucred peer{};
            socklen_t size = sizeof(peer);
            const bool external = !::getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
                                  peer.pid != getpid() && peer.uid == geteuid();
#endif
            if (external || !vfs::paths::installed()) handle_client(client_fd);
            ::close(client_fd);
        }
    }
}

void ControlServer::handle_client(int client_fd) {
    std::string raw_req;
    int req_fd = -1;
    std::string err;
    if (!recv_frame(client_fd, &raw_req, &req_fd, &err)) {
        if (req_fd >= 0) ::close(req_fd);
        return;
    }
    if (req_fd >= 0) ::close(req_fd);

    json::Value req;
    if (!json::parse(raw_req, req, &err)) {
        auto resp = make_err(json::Value(nullptr), -32700, "parse error: " + err);
        send_frame(client_fd, resp.dump(), -1, nullptr);
        return;
    }

    RpcResponse resp = dispatch(req);
    send_frame(client_fd, resp.payload.dump(), resp.attached_fd, nullptr);
}

RpcResponse ControlServer::dispatch(const json::Value& req) {
    const json::Value id = req.has("id") ? req.get("id") : json::Value(1);
    const std::string method = req.get("method").as_string();
    const json::Value params = req.has("params") ? req.get("params") : json::Value(json::Value::Object{});

    if (method == "compat") {
        json::Value report;
        std::string reason;
        if (!backend_.compatibility_report(&report, &reason)) {
            return {make_err(id, -32000, reason), -1};
        }
        return {make_ok(id, std::move(report)), -1};
    }
    if (method == "status") {
        return {make_ok(id, backend_.status_json()), -1};
    }

    if (method == "frame_stats") {
        const bool reset = params.get("reset").as_bool(false);
        const bool include_samples = params.get("includeSamples").as_bool(false);
        return {make_ok(id, backend_.frame_stats_json(reset, include_samples)), -1};
    }

    if (method == "tree" || method == "snapshot") {
        const bool include_image = (method == "snapshot") && params.get("includeImage").as_bool(true);
        runtime::SnapshotResult snap;
        std::string err;
        const bool unmerged = params.get("unmerged").as_bool(false);
        if (backend_.snapshot(&snap, &err, include_image, unmerged) != ARTLET_OK) {
            return {make_err(id, -32000, err), -1};
        }

        json::Value::Object res;
        res["frameId"] = snap.meta.frame_id;
        res["treeVersion"] = snap.meta.tree_version;
        res["inputSequence"] = snap.meta.input_sequence;
        res["timestampNs"] = snap.meta.timestamp_ns;
        res["unmerged"] = unmerged;
        res["tree"] = runtime::nodes_to_json(snap.nodes);

        int attach_fd = -1;
        pal::SharedMemory owned_shm;
        if (include_image && snap.shm_fd >= 0) {
            json::Value::Object img;
            img["width"] = snap.meta.buffer.width;
            img["height"] = snap.meta.buffer.height;
            img["stride"] = snap.meta.buffer.stride;
            img["format"] = "RGBA8888";
            img["byteSize"] = static_cast<uint64_t>(snap.meta.buffer.stride) * snap.meta.buffer.height;
            res["image"] = json::Value(std::move(img));
            owned_shm = std::move(snap.shm_owner);
            attach_fd = owned_shm.valid() ? owned_shm.fd() : snap.shm_fd;
        }
        return RpcResponse{make_ok(id, json::Value(std::move(res))), attach_fd, std::move(owned_shm)};
    }

    if (method == "tap") {
        uint64_t seq = 0;
        std::string err;
        artlet_status_t st = ARTLET_ERR_INVALID_ARG;
        if (params.has("tag") && !params.get("tag").as_string().empty()) {
            st = backend_.tap_tag(params.get("tag").as_string(), &seq, &err);
        } else if (params.has("x") && params.has("y")) {
            st = backend_.tap(static_cast<int32_t>(params.get("x").as_int()),
                              static_cast<int32_t>(params.get("y").as_int()), &seq, &err);
        } else {
            err = "tap requires either 'tag' or ('x', 'y')";
        }
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "touch") {
        const std::string action_str = params.get("action").as_string();
        runtime::TouchAction action = runtime::TouchAction::Cancel;
        if (action_str == "down") {
            action = runtime::TouchAction::Down;
        } else if (action_str == "move") {
            action = runtime::TouchAction::Move;
        } else if (action_str == "up") {
            action = runtime::TouchAction::Up;
        } else if (action_str == "cancel") {
            action = runtime::TouchAction::Cancel;
        } else {
            return {make_err(id, -32001, "touch requires action in {down, move, up, cancel}"), -1};
        }
        if (action != runtime::TouchAction::Cancel && (!params.has("x") || !params.has("y"))) {
            return {make_err(id, -32001, "touch " + action_str + " requires 'x' and 'y'"), -1};
        }
        int32_t x = static_cast<int32_t>(params.get("x").as_int(0));
        int32_t y = static_cast<int32_t>(params.get("y").as_int(0));
        uint64_t seq = 0;
        std::string err;
        if (backend_.touch(action, x, y, &seq, &err) != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "swipe") {
        if (!params.has("x1") || !params.has("y1") || !params.has("x2") || !params.has("y2")) {
            return {make_err(id, -32001, "swipe requires 'x1', 'y1', 'x2', 'y2'"), -1};
        }
        int32_t x1 = static_cast<int32_t>(params.get("x1").as_int());
        int32_t y1 = static_cast<int32_t>(params.get("y1").as_int());
        int32_t x2 = static_cast<int32_t>(params.get("x2").as_int());
        int32_t y2 = static_cast<int32_t>(params.get("y2").as_int());
        int32_t dur = static_cast<int32_t>(params.get("durationMs").as_int(300));
        uint64_t seq = 0;
        std::string err;
        if (backend_.swipe(x1, y1, x2, y2, dur, &seq, &err) != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "long_press") {
        int32_t dur = static_cast<int32_t>(params.get("durationMs").as_int(650));
        uint64_t seq = 0;
        std::string err;
        artlet_status_t st = ARTLET_ERR_INVALID_ARG;
        if (params.has("tag") && !params.get("tag").as_string().empty()) {
            st = backend_.long_press_tag(params.get("tag").as_string(), dur, &seq, &err);
        } else if (params.has("x") && params.has("y")) {
            st = backend_.long_press(static_cast<int32_t>(params.get("x").as_int()),
                                     static_cast<int32_t>(params.get("y").as_int()),
                                     dur, &seq, &err);
        } else {
            err = "long_press requires either 'tag' or ('x', 'y')";
        }
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "scroll") {
        std::string tag = params.get("tag").as_string();
        std::string direction = params.get("direction").as_string("down");
        int32_t distance = static_cast<int32_t>(params.get("distance").as_int(0));
        int32_t dur = static_cast<int32_t>(params.get("durationMs").as_int(320));
        uint64_t seq = 0;
        std::string err;
        if (backend_.scroll(tag, direction, distance, dur, &seq, &err) != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "key") {
        if (!params.has("keycode")) {
            return {make_err(id, -32001, "key requires 'keycode'"), -1};
        }
        uint64_t seq = 0;
        std::string err;
        artlet_status_t st = backend_.key(
            static_cast<int32_t>(params.get("keycode").as_int()), &seq, &err);
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "text") {
        if (!params.has("text")) {
            return {make_err(id, -32001, "text requires 'text'"), -1};
        }
        uint64_t seq = 0;
        std::string err;
        artlet_status_t st = backend_.text(params.get("text").as_string(), &seq, &err);
        if (st != ARTLET_OK) {
            return {make_err(id, -32001, err), -1};
        }
        json::Value::Object res;
        res["inputSequence"] = seq;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "advance_clock") {
        int64_t delta_ms = params.get("deltaMs").as_int(16);
        std::string err;
        if (backend_.advance_clock(delta_ms, &err) != ARTLET_OK) {
            return {make_err(id, -32003, err), -1};
        }
        json::Value::Object res;
        res["advancedMs"] = delta_ms;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "network") {
        int32_t online_mode = -1;
        if (params.has("online")) {
            if (!params.get("online").is_bool()) {
                return {make_err(id, -32602, "online must be a boolean"), -1};
            }
            online_mode = params.get("online").as_bool() ? 1 : 0;
        }
        int32_t latency_ms = -1;
        if (params.has("latencyMs")) {
            const auto& value = params.get("latencyMs");
            if (!value.is_int() || value.as_int() < 0 || value.as_int() > 30000) {
                return {make_err(id, -32602, "latencyMs must be an integer from 0 to 30000"), -1};
            }
            latency_ms = static_cast<int32_t>(value.as_int());
        }
        runtime::NetworkState state;
        std::string err;
        if (backend_.configure_network(online_mode, latency_ms, &state, &err) != ARTLET_OK) {
            return {make_err(id, -32004, err), -1};
        }
        json::Value::Object res;
        res["online"] = state.online;
        res["latencyMs"] = static_cast<int64_t>(state.latency_ms);
        res["transport"] = state.transport;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "picker") {
        const std::string action = params.has("action") && params.get("action").is_string()
                ? params.get("action").as_string() : "";
        if (action == "clear") {
            vfs::documents::clear();
            json::Value::Object res;
            res["action"] = "clear";
            return {make_ok(id, json::Value(std::move(res))), -1};
        }
        if (action == "cancel" || action == "set") {
            std::string entry;
            if (action == "cancel") {
                entry = "CANCEL";
            } else {
                if (!params.has("paths") || !params.get("paths").is_array()
                        || params.get("paths").as_array().empty()) {
                    return {make_err(id, -32602, "picker set requires non-empty 'paths' array"), -1};
                }
                const auto& arr = params.get("paths").as_array();
                for (size_t i = 0; i < arr.size(); ++i) {
                    if (!arr[i].is_string() || arr[i].as_string().empty()) {
                        return {make_err(id, -32602, "picker paths must be non-empty strings"), -1};
                    }
                    if (i > 0) entry.push_back('|');
                    entry += arr[i].as_string();
                }
            }
            vfs::documents::enqueue(entry);
            json::Value::Object res;
            res["action"] = action;
            res["queued"] = entry;
            return {make_ok(id, json::Value(std::move(res))), -1};
        }
        return {make_err(id, -32602, "picker action must be 'set', 'cancel', or 'clear'"), -1};
    }

    if (method == "device_reload") {
        std::string summary;
        std::string err;
        if (backend_.reload_device_config(&summary, &err) != ARTLET_OK) {
            return {make_err(id, -32004, err), -1};
        }
        json::Value::Object res;
        res["reloaded"] = true;
        res["summary"] = summary;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "resize") {
        if (!params.has("width") || !params.has("height")) {
            return {make_err(id, -32602, "resize requires 'width' and 'height'"), -1};
        }
        const auto& wv = params.get("width");
        const auto& hv = params.get("height");
        if (!wv.is_int() || !hv.is_int() || wv.as_int() < 240 || wv.as_int() > 4096 ||
            hv.as_int() < 240 || hv.as_int() > 4096) {
            return {make_err(id, -32602, "width and height must be integers from 240 to 4096"), -1};
        }
        uint32_t dpi = 0;
        if (params.has("dpi")) {
            const auto& dv = params.get("dpi");
            if (!dv.is_int() || dv.as_int() < 120 || dv.as_int() > 640) {
                return {make_err(id, -32602, "dpi must be an integer from 120 to 640"), -1};
            }
            dpi = static_cast<uint32_t>(dv.as_int());
        }
        runtime::DisplayResizeResult r;
        std::string err;
        if (backend_.resize_display(static_cast<uint32_t>(wv.as_int()),
                                    static_cast<uint32_t>(hv.as_int()),
                                    dpi,
                                    /*interactive=*/false,
                                    &r,
                                    &err) != ARTLET_OK) {
            return {make_err(id, -32005, err), -1};
        }
        json::Value::Object res;
        res["width"] = static_cast<uint64_t>(r.width);
        res["height"] = static_cast<uint64_t>(r.height);
        res["dpi"] = static_cast<uint64_t>(r.dpi);
        res["windowMode"] = r.freeform ? "freeform" : "fixed";
        res["handlesResizeInPlace"] = r.handles_resize_in_place;
        res["mode"] = r.mode;
        res["inputSequence"] = r.input_sequence;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "wait_idle") {
        artlet_idle_mode_t mode = parse_idle_mode(params.get("mode").as_string("ui"));
        uint64_t after_input = static_cast<uint64_t>(params.get("afterInput").as_int(0));
        uint32_t timeout_ms = static_cast<uint32_t>(params.get("timeoutMs").as_int(2000));
        artlet_idle_report_t report{};
        std::string err;
        if (backend_.wait_idle(mode, after_input, timeout_ms, &report, &err) != ARTLET_OK) {
            return {make_err(id, -32002, err), -1};
        }
        json::Value::Object res;
        res["idle"] = (report.is_idle != 0);
        res["lastCommittedFrame"] = report.last_committed_frame;
        res["lastInputSequence"] = report.last_input_sequence;
        res["reason"] = report.reason ? report.reason : "ok";
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    if (method == "stop") {
        stop_requested_.store(true, std::memory_order_release);
        json::Value::Object res;
        res["stopping"] = true;
        return {make_ok(id, json::Value(std::move(res))), -1};
    }

    return {make_err(id, -32601, "unknown method: " + method), -1};
}

bool send_rpc(const std::filesystem::path& socket_path,
              const std::string& method,
              const json::Value& params,
              RpcResponse* out_response,
              std::string* error) {
    struct sockaddr_un addr {};
    const std::string path_str = socket_path.string();
    if (path_str.size() >= sizeof(addr.sun_path)) {
        if (error) *error = "Unix socket path too long: " + path_str;
        return false;
    }

    int fd = create_socket();
    if (fd < 0) {
        if (error) *error = std::string("socket failed: ") + std::strerror(errno);
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path_str.c_str(), sizeof(addr.sun_path) - 1);

    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) *error = std::string("connect(") + path_str + ") failed: " + std::strerror(errno);
        ::close(fd);
        return false;
    }

    json::Value::Object req;
    req["jsonrpc"] = "2.0";
    req["id"] = 1;
    req["method"] = method;
    req["params"] = params;

    if (!send_frame(fd, json::Value(std::move(req)).dump(), -1, error)) {
        ::close(fd);
        return false;
    }

    std::string raw_resp;
    int received_fd = -1;
    if (!recv_frame(fd, &raw_resp, &received_fd, error)) {
        ::close(fd);
        return false;
    }
    ::close(fd);

    json::Value parsed;
    if (!json::parse(raw_resp, parsed, error)) {
        if (received_fd >= 0) ::close(received_fd);
        return false;
    }

    if (out_response) {
        out_response->payload = std::move(parsed);
        out_response->attached_fd = received_fd;
    } else if (received_fd >= 0) {
        ::close(received_fd);
    }
    return true;
}

}  // namespace artlet::agent
