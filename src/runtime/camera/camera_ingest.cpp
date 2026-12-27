#include "runtime/camera/camera_ingest.hpp"

#include "media/ingest/rtmp_session.hpp"
#include "media/video_codec.hpp"
#include "media/video_native.hpp"
#include "platform/pal.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace artlet::runtime::art::camera {
namespace {

constexpr size_t kMaxUnauthConnections = 4u;
constexpr size_t kMaxTotalConnections = 6u;  // 4 unauth + up to 2 publishing slots
constexpr size_t kMaxAcceptsPerTick = 16u;
constexpr size_t kMaxReadsPerClientPerTick = 4u;
constexpr size_t kMaxQueuedAus = 4u;
constexpr size_t kMaxQueuedBytes = 8u * 1024u * 1024u;
constexpr int64_t kMaxQueuedAgeNs = 150LL * 1'000'000LL;  // 150 ms
constexpr int64_t kFpsWindowNs = 1'000'000'000LL;         // 1 s

#ifndef MSG_NOSIGNAL
constexpr int kSendFlags = 0;
#else
constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

bool set_cloexec_nonblock(int fd) {
    if (fd < 0) return false;
    int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags < 0 || ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) {
        return false;
    }
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        return false;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return true;
}

int create_tcp_socket() {
#if defined(__linux__)
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    return fd;
#else
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0 && !set_cloexec_nonblock(fd)) {
        ::close(fd);
        return -1;
    }
    return fd;
#endif
}

int accept_tcp_socket(int listen_fd, sockaddr_in* peer_out) {
    socklen_t len = sizeof(*peer_out);
#if defined(__linux__)
    return ::accept4(listen_fd, reinterpret_cast<sockaddr*>(peer_out), &len,
                     SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(peer_out), &len);
    if (fd >= 0 && !set_cloexec_nonblock(fd)) {
        ::close(fd);
        return -1;
    }
    return fd;
#endif
}

bool create_wakeup_pipe(int fds[2]) {
    fds[0] = fds[1] = -1;
    if (::pipe(fds) != 0) return false;
    if (!set_cloexec_nonblock(fds[0]) || !set_cloexec_nonblock(fds[1])) {
        ::close(fds[0]);
        ::close(fds[1]);
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
}

std::string format_peer_addr(const sockaddr_in& addr) {
    char ip[INET_ADDRSTRLEN] = {};
    if (!::inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip))) {
        std::strcpy(ip, "127.0.0.1");
    }
    return std::string(ip) + ":" + std::to_string(ntohs(addr.sin_port));
}

// Builds a minimal valid ISO avcC box from raw SPS + PPS NAL units and NAL length size.
std::vector<uint8_t> build_avcc_from_sps_pps(const std::vector<uint8_t>& sps,
                                             const std::vector<uint8_t>& pps,
                                             int nal_length_size) {
    if (sps.size() < 4 || sps.size() > 65535u || pps.empty() || pps.size() > 65535u) {
        return {};
    }
    const int nls = std::clamp(nal_length_size, 1, 4);
    std::vector<uint8_t> avcc;
    avcc.reserve(11u + sps.size() + pps.size());
    avcc.push_back(1u);
    avcc.push_back(sps[1]);
    avcc.push_back(sps[2]);
    avcc.push_back(sps[3]);
    avcc.push_back(static_cast<uint8_t>(0xFCu | static_cast<uint8_t>(nls - 1)));
    avcc.push_back(0xE1u);  // 1 SPS
    avcc.push_back(static_cast<uint8_t>((sps.size() >> 8) & 0xFFu));
    avcc.push_back(static_cast<uint8_t>(sps.size() & 0xFFu));
    avcc.insert(avcc.end(), sps.begin(), sps.end());
    avcc.push_back(1u);  // 1 PPS
    avcc.push_back(static_cast<uint8_t>((pps.size() >> 8) & 0xFFu));
    avcc.push_back(static_cast<uint8_t>(pps.size() & 0xFFu));
    avcc.insert(avcc.end(), pps.begin(), pps.end());
    return avcc;
}

const char* fit_mode_name(CameraFitMode fit) {
    return (fit == CameraFitMode::Contain) ? "contain" : "cover";
}

std::string rotation_mode_name(CameraRotationMode rot) {
    if (rot == CameraRotationMode::Auto) return "auto";
    return std::to_string(static_cast<int>(rot));
}

}  // namespace

CameraIngestService& CameraIngestService::instance() {
    static CameraIngestService* svc = new CameraIngestService();
    return *svc;
}

CameraIngestService::~CameraIngestService() {
    stop();
}

bool CameraIngestService::start(const CameraIngestConfig& config, std::string* error) {
    stop();

    {
        std::lock_guard<std::mutex> lock(state_mu_);
        config_ = config;
        config_.rtmp_slots_mask &= 0x3u;
        started_ = false;
        listening_ = false;
        decoder_unavailable_ = false;
        bound_port_ = 0;
    }

    CameraSourceRegistry::instance().set_live_transform(config.fit, config.rotation);

    if ((config.rtmp_slots_mask & 0x3u) == 0) {
        return true;
    }

    // Check hardware H.264 decoder availability before opening any listening socket.
    // Phase 1 keeps Artlet runnable with static/synthetic fallback if HW decode is unavailable.
    if (!artlet::media::hardware().avc_decode) {
        std::lock_guard<std::mutex> lock(state_mu_);
        started_ = true;
        listening_ = false;
        decoder_unavailable_ = true;
        for (int i = 0; i < 2; ++i) {
            std::lock_guard<std::mutex> sl(slots_[i].mu);
            slots_[i].rtmp_enabled = ((config.rtmp_slots_mask & (1u << i)) != 0);
            slots_[i].device_enabled = CameraSourceRegistry::instance().slot_config(i).enabled;
        }
        std::fprintf(stderr,
                     "[Artlet][Camera] Warning: hardware H.264 decoder unavailable; RTMP camera "
                     "ingest disabled (using static/synthetic fallback).\n");
        return true;
    }

    if (!create_wakeup_pipe(wake_pipe_)) {
        if (error) *error = std::string("failed to create camera ingest wakeup pipe: ") + std::strerror(errno);
        return false;
    }

    int fd = create_tcp_socket();
    if (fd < 0) {
        if (error) *error = std::string("failed to create camera RTMP socket: ") + std::strerror(errno);
        ::close(wake_pipe_[0]);
        ::close(wake_pipe_[1]);
        wake_pipe_[0] = wake_pipe_[1] = -1;
        return false;
    }

    int reuse = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(config.port);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) {
            *error = "failed to bind RTMP camera listener on 127.0.0.1:" +
                     std::to_string(config.port) + ": " + std::strerror(errno);
        }
        ::close(fd);
        ::close(wake_pipe_[0]);
        ::close(wake_pipe_[1]);
        wake_pipe_[0] = wake_pipe_[1] = -1;
        return false;
    }

    if (::listen(fd, 8) != 0) {
        if (error) *error = std::string("failed to listen on camera RTMP socket: ") + std::strerror(errno);
        ::close(fd);
        ::close(wake_pipe_[0]);
        ::close(wake_pipe_[1]);
        wake_pipe_[0] = wake_pipe_[1] = -1;
        return false;
    }

    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    uint16_t actual_port = config.port;
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0) {
        actual_port = ntohs(bound.sin_port);
    }

    listen_fd_ = fd;
    stop_io_.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(state_mu_);
        started_ = true;
        listening_ = true;
        decoder_unavailable_ = false;
        bound_port_ = actual_port;
    }

    for (int i = 0; i < 2; ++i) {
        const bool rtmp_en = ((config.rtmp_slots_mask & (1u << i)) != 0);
        const bool dev_en = CameraSourceRegistry::instance().slot_config(i).enabled;
        auto& s = slots_[i];
        {
            std::lock_guard<std::mutex> sl(s.mu);
            s.stop_requested = false;
            s.rtmp_enabled = rtmp_en;
            s.device_enabled = dev_en;
            s.active_session_id = 0;
            s.config_gen = 0;
            s.publisher_addr.clear();
            s.pending_avcc.clear();
            s.active_normalized_config.clear();
            s.active_nal_length_size = 0;
            s.active_sps.clear();
            s.active_pps.clear();
            s.config_dirty = false;
            s.reset_decoder = false;
            s.waiting_for_idr = true;
            s.queue.clear();
            s.queued_bytes = 0;
            s.decoder_name.clear();
            s.width = 0;
            s.height = 0;
            s.dropped_access_units = 0;
            s.decoder_resets = 0;
            s.recent_frame_ns.clear();
            if (rtmp_en) {
                s.live_slot = std::make_shared<LiveCameraSlot>();
            } else {
                s.live_slot.reset();
            }
        }
        if (rtmp_en) {
            CameraSourceRegistry::instance().set_live_slot(i, s.live_slot);
            s.thread = std::thread(&CameraIngestService::decoder_loop, this, i);
        }
    }

    CameraSourceRegistry::instance().set_config_change_callback(
        [this](int32_t camera_id, bool enabled) {
            this->on_camera_config_changed(camera_id, enabled);
        });

    io_thread_ = std::thread(&CameraIngestService::io_loop, this);
    return true;
}

void CameraIngestService::stop() {
    // Synchronously wait for any in-flight config callback before closing wake_pipe_.
    CameraSourceRegistry::instance().set_config_change_callback(nullptr);

    stop_io_.store(true, std::memory_order_release);
    wake_io_loop();
    if (io_thread_.joinable()) {
        io_thread_.join();
    }

    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    {
        // Close write end strictly before read end under wake_mu_ so no concurrent
        // wake_io_loop() can hit SIGPIPE or write to a recycled descriptor.
        std::lock_guard<std::mutex> wlock(wake_mu_);
        if (wake_pipe_[1] >= 0) {
            ::close(wake_pipe_[1]);
            wake_pipe_[1] = -1;
        }
        if (wake_pipe_[0] >= 0) {
            ::close(wake_pipe_[0]);
            wake_pipe_[0] = -1;
        }
    }

    for (int i = 0; i < 2; ++i) {
        CameraSourceRegistry::instance().set_live_slot(i, nullptr);
        auto& s = slots_[i];
        {
            std::lock_guard<std::mutex> sl(s.mu);
            s.stop_requested = true;
            s.active_session_id = 0;
            ++s.config_gen;
            s.publisher_addr.clear();
            s.decoder_name.clear();
            s.width = 0;
            s.height = 0;
            s.queue.clear();
            s.queued_bytes = 0;
            s.reset_decoder = true;
            if (s.live_slot) s.live_slot->clear();
        }
        s.cv.notify_all();
        if (s.thread.joinable()) {
            s.thread.join();
        }
        {
            std::lock_guard<std::mutex> sl(s.mu);
            s.live_slot.reset();
            s.rtmp_enabled = false;
            s.recent_frame_ns.clear();
        }
    }

    std::lock_guard<std::mutex> lock(state_mu_);
    started_ = false;
    listening_ = false;
    decoder_unavailable_ = false;
    bound_port_ = 0;
    config_ = {};
}

bool CameraIngestService::is_configured() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return started_ && (config_.rtmp_slots_mask != 0);
}

bool CameraIngestService::is_listening() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return listening_;
}

bool CameraIngestService::is_decoder_unavailable() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return decoder_unavailable_;
}

uint16_t CameraIngestService::bound_port() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return bound_port_;
}

uint32_t CameraIngestService::rtmp_slots_mask() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return config_.rtmp_slots_mask;
}

void CameraIngestService::wake_io_loop() {
    std::lock_guard<std::mutex> wlock(wake_mu_);
    if (wake_pipe_[1] >= 0) {
        const uint8_t b = 1;
        [[maybe_unused]] const ssize_t n = ::write(wake_pipe_[1], &b, 1);
    }
}

void CameraIngestService::on_camera_config_changed(int32_t camera_id, bool enabled) {
    if (camera_id < 0 || camera_id > 1 || stop_io_.load(std::memory_order_acquire)) return;
    uint64_t session_to_drop = 0;
    {
        auto& s = slots_[camera_id];
        std::lock_guard<std::mutex> sl(s.mu);
        s.device_enabled = enabled;
        if (!enabled && s.active_session_id != 0) {
            session_to_drop = s.active_session_id;
            s.active_session_id = 0;
            ++s.config_gen;
            s.publisher_addr.clear();
            s.decoder_name.clear();
            s.width = 0;
            s.height = 0;
            s.active_nal_length_size = 0;
            s.queue.clear();
            s.queued_bytes = 0;
            s.recent_frame_ns.clear();
            s.reset_decoder = true;
            s.waiting_for_idr = true;
            if (s.live_slot) s.live_slot->clear();
        }
    }
    if (session_to_drop != 0) {
        slots_[camera_id].cv.notify_one();
        {
            std::lock_guard<std::mutex> dlock(disconnect_mu_);
            force_disconnect_session_[camera_id] = session_to_drop;
        }
        wake_io_loop();
    }
}

bool CameraIngestService::try_acquire_slot(int32_t slot_id,
                                           uint64_t session_id,
                                           const std::string& peer_addr,
                                           std::string* reject_reason) {
    if (slot_id < 0 || slot_id > 1) {
        if (reject_reason) *reject_reason = "Invalid camera slot";
        return false;
    }
    // device_enabled is updated strictly by start() and serialized on_camera_config_changed()
    // callbacks; reading it under s.mu avoids TOCTOU overwrite with stale registry snapshots.
    auto& s = slots_[slot_id];
    std::lock_guard<std::mutex> sl(s.mu);
    if (!s.rtmp_enabled) {
        if (reject_reason) {
            *reject_reason = std::string(slot_id == 0 ? "back" : "front") +
                             " camera RTMP ingest is not enabled";
        }
        return false;
    }
    if (!s.device_enabled) {
        if (reject_reason) {
            *reject_reason = std::string(slot_id == 0 ? "back" : "front") +
                             " camera is disabled in device configuration";
        }
        return false;
    }
    if (s.active_session_id != 0) {
        if (reject_reason) {
            *reject_reason = std::string(slot_id == 0 ? "back" : "front") +
                             " camera already has an active publisher";
        }
        return false;
    }

    s.active_session_id = session_id;
    ++s.config_gen;
    s.publisher_addr = peer_addr;
    s.pending_avcc.clear();
    s.active_normalized_config.clear();
    s.active_nal_length_size = 0;
    s.active_sps.clear();
    s.active_pps.clear();
    s.config_dirty = false;
    s.reset_decoder = true;
    s.waiting_for_idr = true;
    s.queue.clear();
    s.queued_bytes = 0;
    s.decoder_name.clear();
    s.width = 0;
    s.height = 0;
    s.recent_frame_ns.clear();
    if (s.live_slot) s.live_slot->set_active_session(session_id);
    return true;
}

void CameraIngestService::on_stream_config(int32_t slot_id,
                                           uint64_t session_id,
                                           media::ingest::StreamConfig config) {
    if (slot_id < 0 || slot_id > 1) return;

    int length_size = 0;
    artlet::media::Buffer normalized;
    if (!artlet::media::normalize_config(/*hevc=*/false, config.config, length_size, normalized)) {
        return;
    }
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    for (auto nal : artlet::media::units(normalized)) {
        const int nt = artlet::media::nal_type(/*hevc=*/false, nal);
        if (nt == 7) sps.assign(nal.begin(), nal.end());
        else if (nt == 8) pps.assign(nal.begin(), nal.end());
    }

    auto& s = slots_[slot_id];
    bool wake = false;
    {
        std::lock_guard<std::mutex> sl(s.mu);
        if (s.active_session_id != session_id) return;
        // Ignore identical repeated avcC headers (including matching NAL length framing).
        if (!s.active_normalized_config.empty() &&
            s.active_normalized_config == normalized &&
            s.active_nal_length_size == length_size) {
            return;
        }
        ++s.config_gen;
        s.active_normalized_config = std::move(normalized);
        s.active_nal_length_size = length_size;
        s.active_sps = std::move(sps);
        s.active_pps = std::move(pps);
        s.pending_avcc = std::move(config.config);
        s.config_dirty = true;
        s.waiting_for_idr = true;
        s.dropped_access_units += s.queue.size();
        s.queue.clear();
        s.queued_bytes = 0;
        wake = true;
    }
    if (wake) s.cv.notify_one();
}

void CameraIngestService::on_access_unit(int32_t slot_id,
                                         uint64_t session_id,
                                         media::ingest::AccessUnit au) {
    if (slot_id < 0 || slot_id > 1) return;

    auto& s = slots_[slot_id];
    bool wake = false;
    {
        std::lock_guard<std::mutex> sl(s.mu);
        if (s.active_session_id != session_id) return;

        // Detect mid-stream inline SPS/PPS changes even when the publisher does not resend avcC.
        if (!au.inline_sps.empty() || !au.inline_pps.empty()) {
            const bool sps_changed = !au.inline_sps.empty() && au.inline_sps != s.active_sps;
            const bool pps_changed = !au.inline_pps.empty() && au.inline_pps != s.active_pps;
            if (sps_changed || pps_changed) {
                if (!au.inline_sps.empty()) s.active_sps = au.inline_sps;
                if (!au.inline_pps.empty()) s.active_pps = au.inline_pps;
                auto rebuilt = build_avcc_from_sps_pps(s.active_sps, s.active_pps, au.nal_length_size);
                if (!rebuilt.empty()) {
                    int len_sz = 0;
                    artlet::media::Buffer norm;
                    if (artlet::media::normalize_config(false, rebuilt, len_sz, norm)) {
                        ++s.config_gen;
                        s.active_normalized_config = std::move(norm);
                        s.active_nal_length_size = len_sz;
                        s.pending_avcc = std::move(rebuilt);
                        s.config_dirty = true;
                        s.waiting_for_idr = true;
                        s.dropped_access_units += s.queue.size();
                        s.queue.clear();
                        s.queued_bytes = 0;
                    }
                }
            }
        }

        if (s.waiting_for_idr) {
            if (!au.is_idr) {
                ++s.dropped_access_units;
                return;
            }
            s.waiting_for_idr = false;
        }

        const bool aged_out =
            !s.queue.empty() && (au.received_ns - s.queue.front().received_ns > kMaxQueuedAgeNs);
        const bool full =
            (s.queue.size() >= kMaxQueuedAus) ||
            (s.queued_bytes + au.data.size() > kMaxQueuedBytes) ||
            aged_out;

        if (full) {
            // Never drop into the middle of a P/B reference chain: flush obsolete AUs and
            // recover cleanly at the incoming IDR or wait for the next IDR.
            s.dropped_access_units += s.queue.size();
            s.queue.clear();
            s.queued_bytes = 0;
            if (!au.is_idr) {
                ++s.dropped_access_units;
                s.waiting_for_idr = true;
                return;
            }
        }

        s.queued_bytes += au.data.size();
        s.queue.push_back(std::move(au));
        wake = true;
    }
    if (wake) s.cv.notify_one();
}

void CameraIngestService::on_stream_end(int32_t slot_id, uint64_t session_id) {
    if (slot_id < 0 || slot_id > 1) return;
    auto& s = slots_[slot_id];
    {
        std::lock_guard<std::mutex> sl(s.mu);
        if (s.active_session_id != session_id) return;
        s.active_session_id = 0;
        ++s.config_gen;
        s.publisher_addr.clear();
        s.decoder_name.clear();
        s.width = 0;
        s.height = 0;
        s.pending_avcc.clear();
        s.active_normalized_config.clear();
        s.active_nal_length_size = 0;
        s.active_sps.clear();
        s.active_pps.clear();
        s.config_dirty = false;
        s.reset_decoder = true;
        s.waiting_for_idr = true;
        s.queue.clear();
        s.queued_bytes = 0;
        s.recent_frame_ns.clear();
        if (s.live_slot) s.live_slot->clear();
    }
    s.cv.notify_one();
}

void CameraIngestService::io_loop() {
    struct Client {
        int fd = -1;
        std::unique_ptr<media::ingest::RtmpSession> session;
    };
    std::vector<Client> clients;
    uint8_t read_buf[65536];

    while (!stop_io_.load(std::memory_order_acquire)) {
        // Apply any forced session disconnects triggered by `ctl device reload`.
        uint64_t forced[2] = {0, 0};
        {
            std::lock_guard<std::mutex> dlock(disconnect_mu_);
            forced[0] = force_disconnect_session_[0];
            forced[1] = force_disconnect_session_[1];
            force_disconnect_session_[0] = 0;
            force_disconnect_session_[1] = 0;
        }
        if (forced[0] != 0 || forced[1] != 0) {
            for (auto& c : clients) {
                const uint64_t sid = c.session->session_id();
                if (sid == forced[0] || sid == forced[1]) {
                    c.session->close();
                }
            }
        }

        std::vector<pollfd> pfds;
        pfds.reserve(2u + clients.size());
        pfds.push_back(pollfd{wake_pipe_[0], POLLIN, 0});
        pfds.push_back(pollfd{listen_fd_, POLLIN, 0});
        for (const auto& c : clients) {
            short events = 0;
            if (c.session->wants_read()) events |= POLLIN;
            if (c.session->has_outgoing()) events |= POLLOUT;
            pfds.push_back(pollfd{c.fd, events, 0});
        }

        const int pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (stop_io_.load(std::memory_order_acquire)) break;

        // Drain wakeup pipe.
        if ((pfds[0].revents & POLLIN) != 0) {
            uint8_t drain[64];
            while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
        }

        const int64_t now_ns = pal::host_monotonic_ns();

        // Accept new TCP connections (loopback only, bounded per tick and unauth cap).
        if ((pfds[1].revents & POLLIN) != 0) {
            for (size_t accepted = 0;
                 accepted < kMaxAcceptsPerTick && !stop_io_.load(std::memory_order_acquire);
                 ++accepted) {
                sockaddr_in peer{};
                int cfd = accept_tcp_socket(listen_fd_, &peer);
                if (cfd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                    break;
                }
                size_t unauth_count = 0;
                for (const auto& c : clients) {
                    if (!c.session->is_publishing()) ++unauth_count;
                }
                if (clients.size() >= kMaxTotalConnections || unauth_count >= kMaxUnauthConnections) {
                    ::close(cfd);
                    continue;
                }
                const uint64_t sid = next_session_id_++;
                auto sess = std::make_unique<media::ingest::RtmpSession>(
                    sid, format_peer_addr(peer), *this, now_ns);
                clients.push_back(Client{cfd, std::move(sess)});
            }
        }

        // Service existing connections with bounded work per tick so shutdown/timeouts stay responsive.
        const size_t polled_clients = pfds.size() - 2u;
        for (size_t i = 0;
             i < polled_clients && !stop_io_.load(std::memory_order_acquire);
             ++i) {
            auto& c = clients[i];
            const short revents = pfds[2u + i].revents;

            if ((revents & (POLLERR | POLLNVAL)) != 0) {
                c.session->close();
                continue;
            }
            if ((revents & POLLOUT) != 0 && c.session->has_outgoing()) {
                while (c.session->has_outgoing() && !stop_io_.load(std::memory_order_acquire)) {
                    auto out = c.session->outgoing_span();
                    const ssize_t n = ::send(c.fd, out.data(), out.size(), kSendFlags);
                    if (n > 0) {
                        c.session->consume_outgoing(static_cast<size_t>(n));
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        c.session->close();
                        break;
                    }
                }
            }
            if (c.session->wants_read() && (revents & POLLIN) != 0) {
                for (size_t rcount = 0;
                     rcount < kMaxReadsPerClientPerTick &&
                     c.session->wants_read() &&
                     !stop_io_.load(std::memory_order_acquire);
                     ++rcount) {
                    const ssize_t n = ::recv(c.fd, read_buf, sizeof(read_buf), 0);
                    if (n > 0) {
                        if (!c.session->on_bytes({read_buf, static_cast<size_t>(n)}, now_ns)) {
                            break;
                        }
                    } else if (n == 0) {
                        c.session->close();
                        break;
                    } else if (errno == EINTR) {
                        continue;
                    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    } else {
                        c.session->close();
                        break;
                    }
                }
                // Try an immediate nonblocking flush of handshake/command replies.
                while (!c.session->should_close() && c.session->has_outgoing() &&
                       !stop_io_.load(std::memory_order_acquire)) {
                    auto out = c.session->outgoing_span();
                    const ssize_t n = ::send(c.fd, out.data(), out.size(), kSendFlags);
                    if (n > 0) {
                        c.session->consume_outgoing(static_cast<size_t>(n));
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        c.session->close();
                        break;
                    }
                }
            }
            if ((revents & POLLHUP) != 0 && !c.session->has_outgoing()) {
                c.session->close();
            }
            if (c.session->is_timed_out(now_ns)) {
                c.session->close();
            }
        }

        // Prune closed connections.
        size_t keep = 0;
        for (size_t i = 0; i < clients.size(); ++i) {
            if (clients[i].session->should_close()) {
                clients[i].session->close();
                ::close(clients[i].fd);
                continue;
            }
            if (keep != i) clients[keep] = std::move(clients[i]);
            ++keep;
        }
        clients.resize(keep);
    }

    for (auto& c : clients) {
        c.session->close();
        ::close(c.fd);
    }
    clients.clear();
}

void CameraIngestService::decoder_loop(int32_t slot_id) {
    auto& s = slots_[slot_id];
    std::unique_ptr<artlet::media::Decoder> decoder;
    std::vector<artlet::media::Picture> pictures;
    pictures.reserve(4);
    // Bounded PTS -> receive-timestamp table so B-frame reordered output frames retain
    // their real receive time and stalled frames cannot be stamped as newly fresh.
    std::deque<std::pair<int64_t, int64_t>> pts_received_ns;

    auto lookup_received_ns = [&](int64_t pts_us, int64_t fallback_ns) -> int64_t {
        for (auto it = pts_received_ns.begin(); it != pts_received_ns.end(); ++it) {
            if (it->first == pts_us) {
                const int64_t ts = it->second;
                pts_received_ns.erase(it);
                return ts;
            }
        }
        return fallback_ns;
    };

    while (true) {
        media::ingest::AccessUnit au;
        bool has_au = false;
        bool need_reset = false;
        bool need_reopen = false;
        uint64_t au_session_id = 0;
        uint64_t au_config_gen = 0;
        std::vector<uint8_t> avcc;

        {
            std::unique_lock<std::mutex> lock(s.mu);
            s.cv.wait(lock, [&]() {
                return s.stop_requested || s.reset_decoder || !s.queue.empty();
            });
            if (s.stop_requested) {
                break;
            }
            if (s.reset_decoder) {
                s.reset_decoder = false;
                need_reset = true;
            }
            if (!s.queue.empty()) {
                const int64_t now_ns = pal::host_monotonic_ns();
                // Enforce queue-age freshness at dequeue as well as enqueue so stalled
                // queued AUs cannot linger indefinitely when the publisher stops sending.
                if (now_ns - s.queue.front().received_ns > kMaxQueuedAgeNs) {
                    // Preserve the newest IDR if it is still within the freshness window.
                    size_t fresh_idr_idx = s.queue.size();
                    for (size_t idx = s.queue.size(); idx > 0; --idx) {
                        const auto& item = s.queue[idx - 1];
                        if (item.is_idr && (now_ns - item.received_ns <= kMaxQueuedAgeNs)) {
                            fresh_idr_idx = idx - 1;
                            break;
                        }
                    }
                    if (fresh_idr_idx < s.queue.size()) {
                        for (size_t k = 0; k < fresh_idr_idx; ++k) {
                            if (s.queued_bytes >= s.queue.front().data.size()) {
                                s.queued_bytes -= s.queue.front().data.size();
                            } else {
                                s.queued_bytes = 0;
                            }
                            s.queue.pop_front();
                            ++s.dropped_access_units;
                        }
                    } else {
                        s.dropped_access_units += s.queue.size();
                        s.queue.clear();
                        s.queued_bytes = 0;
                        s.waiting_for_idr = true;
                    }
                }
            }
            if (!s.queue.empty()) {
                au = std::move(s.queue.front());
                s.queue.pop_front();
                if (s.queued_bytes >= au.data.size()) s.queued_bytes -= au.data.size();
                else s.queued_bytes = 0;
                has_au = true;
                au_session_id = au.session_id;
                au_config_gen = s.config_gen;
                if (s.config_dirty || (!decoder && !s.pending_avcc.empty())) {
                    avcc = s.pending_avcc;
                    s.config_dirty = false;
                    need_reopen = true;
                }
            }
        }

        if (need_reset) {
            decoder.reset();
            pts_received_ns.clear();
        }
        if (!has_au) {
            continue;
        }

        if (need_reopen) {
            const bool had_decoder = (decoder != nullptr);
            decoder.reset();
            pts_received_ns.clear();
            decoder = artlet::media::Decoder::open(/*hevc=*/false, avcc);
            std::lock_guard<std::mutex> lock(s.mu);
            if (had_decoder) ++s.decoder_resets;
            if (!decoder) {
                if (s.active_session_id == au_session_id && s.config_gen == au_config_gen) {
                    s.waiting_for_idr = true;
                    s.config_dirty = !s.pending_avcc.empty();
                    s.dropped_access_units += s.queue.size() + 1u;
                    s.queue.clear();
                    s.queued_bytes = 0;
                }
                continue;
            }
            if (s.active_session_id == au_session_id && s.config_gen == au_config_gen) {
                s.decoder_name = decoder->name();
            }
        }

        if (!decoder) {
            std::lock_guard<std::mutex> lock(s.mu);
            if (s.active_session_id == au_session_id && s.config_gen == au_config_gen) {
                s.waiting_for_idr = true;
                ++s.dropped_access_units;
            }
            continue;
        }

        pts_received_ns.emplace_back(au.pts_us, au.received_ns);
        while (pts_received_ns.size() > 32u) {
            pts_received_ns.pop_front();
        }

        pictures.clear();
        const bool ok = decoder->decode(au.data, au.pts_us, artlet::media::PixelFormat::Rgba, pictures);
        if (!ok) {
            decoder.reset();
            pts_received_ns.clear();
            std::lock_guard<std::mutex> lock(s.mu);
            ++s.decoder_resets;
            if (s.active_session_id == au_session_id && s.config_gen == au_config_gen) {
                s.waiting_for_idr = true;
                s.config_dirty = !s.pending_avcc.empty();
                s.dropped_access_units += s.queue.size();
                s.queue.clear();
                s.queued_bytes = 0;
            }
            continue;
        }

        if (pictures.empty()) {
            continue;
        }

        const int64_t now_ns = pal::host_monotonic_ns();
        for (auto& pic : pictures) {
            if (pic.width <= 0 || pic.height <= 0 || pic.pixels.empty()) continue;
            const int64_t frame_recv_ns = std::min(now_ns, lookup_received_ns(pic.pts_us, au.received_ns));
            // Do not resurrect already-stale frames if decoding stalled past the freshness window.
            if (now_ns - frame_recv_ns > LiveCameraSlot::kDefaultStaleTimeoutNs) {
                continue;
            }

            auto frame = std::make_shared<CameraFrame>();
            frame->width = pic.width;
            frame->height = pic.height;
            frame->stride_bytes = pic.width * 4;
            frame->is_live = true;
            frame->rgba = std::move(pic.pixels);

            std::lock_guard<std::mutex> lock(s.mu);
            if (s.active_session_id != au_session_id || s.config_gen != au_config_gen) {
                break;
            }
            if (!s.live_slot || !s.live_slot->publish(au_session_id, std::move(frame), frame_recv_ns)) {
                break;
            }
            s.width = pic.width;
            s.height = pic.height;
            if (s.decoder_name.empty()) s.decoder_name = decoder->name();
            s.recent_frame_ns.push_back(now_ns);
            while (!s.recent_frame_ns.empty() &&
                   (now_ns - s.recent_frame_ns.front()) > kFpsWindowNs) {
                s.recent_frame_ns.pop_front();
            }
        }
    }

    decoder.reset();
}

json::Value CameraIngestService::status_json() const {
    CameraIngestConfig cfg;
    bool listening = false;
    bool dec_unavail = false;
    uint16_t port = 0;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        cfg = config_;
        listening = listening_;
        dec_unavail = decoder_unavailable_;
        port = bound_port_;
    }

    const int64_t now_ns = pal::host_monotonic_ns();
    auto& reg = CameraSourceRegistry::instance();

    json::Value::Object root;
    root["protocol"] = "rtmp";
    root["listening"] = listening;
    root["bind"] = "127.0.0.1";
    root["port"] = static_cast<int64_t>(port);
    root["fit"] = fit_mode_name(reg.live_fit_mode());
    root["rotation"] = rotation_mode_name(reg.live_rotation_mode());

    json::Value::Object slots_obj;
    static constexpr const char* kSlotNames[2] = {"back", "front"};
    for (int i = 0; i < 2; ++i) {
        const auto slot_cfg = reg.slot_config(i);
        const bool session_open = reg.is_session_open(i);
        const bool rtmp_en = ((cfg.rtmp_slots_mask & (1u << i)) != 0);

        json::Value::Object s_obj;
        s_obj["enabled"] = slot_cfg.enabled;
        s_obj["rtmpEnabled"] = rtmp_en;
        s_obj["sessionOpen"] = session_open;

        const auto& s = slots_[i];
        std::lock_guard<std::mutex> sl(s.mu);

        const bool has_pub = (s.active_session_id != 0);
        int64_t frame_age_ms = -1;
        if (s.live_slot) {
            frame_age_ms = s.live_slot->latest_frame_age_ms(now_ns);
        }

        // Compute recent decoded FPS over the trailing 1s window.
        double fps = 0.0;
        if (has_pub && !s.recent_frame_ns.empty()) {
            size_t count_in_window = 0;
            int64_t first_ts = 0;
            int64_t last_ts = 0;
            for (int64_t ts : s.recent_frame_ns) {
                if (now_ns - ts <= kFpsWindowNs) {
                    if (count_in_window == 0) first_ts = ts;
                    last_ts = ts;
                    ++count_in_window;
                }
            }
            if (count_in_window >= 2) {
                const int64_t span_ns = last_ts - first_ts;
                if (span_ns >= 50'000'000LL) {
                    const double raw_fps =
                        static_cast<double>(count_in_window - 1) * 1e9 / static_cast<double>(span_ns);
                    fps = std::round(raw_fps * 10.0) / 10.0;
                } else {
                    fps = static_cast<double>(count_in_window);
                }
            } else if (count_in_window == 1) {
                fps = 1.0;
            }
        }

        std::string state;
        if (!slot_cfg.enabled || !rtmp_en) {
            state = "disabled";
        } else if (dec_unavail) {
            state = "decoder_unavailable";
        } else if (!listening) {
            state = "disabled";
        } else if (!has_pub) {
            state = "listening";
        } else if (frame_age_ms < 0) {
            state = "connecting";
        } else if (frame_age_ms * 1'000'000LL <= LiveCameraSlot::kDefaultStaleTimeoutNs) {
            state = "live";
        } else {
            state = "stalled";
        }

        if (has_pub) {
            s_obj["publisher"] = s.publisher_addr;
        } else {
            s_obj["publisher"] = nullptr;
        }
        s_obj["state"] = state;
        s_obj["codec"] = (has_pub && !s.active_normalized_config.empty()) ? json::Value("avc") : json::Value(nullptr);
        s_obj["decoder"] = !s.decoder_name.empty() ? json::Value(s.decoder_name) : json::Value(nullptr);
        s_obj["width"] = static_cast<int64_t>(has_pub ? s.width : 0);
        s_obj["height"] = static_cast<int64_t>(has_pub ? s.height : 0);
        s_obj["fps"] = fps;
        if (frame_age_ms >= 0) {
            s_obj["frameAgeMs"] = frame_age_ms;
        } else {
            s_obj["frameAgeMs"] = nullptr;
        }
        s_obj["queuedAccessUnits"] = static_cast<uint64_t>(s.queue.size());
        s_obj["droppedAccessUnits"] = s.dropped_access_units;
        s_obj["decoderResets"] = s.decoder_resets;

        slots_obj[kSlotNames[i]] = json::Value(std::move(s_obj));
    }

    root["slots"] = json::Value(std::move(slots_obj));
    return json::Value(std::move(root));
}

}  // namespace artlet::runtime::art::camera
