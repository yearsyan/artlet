#include "guest/abi/arm64_libc.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/rewriter/platform.hpp"
#include "platform/resource_limits.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libproc.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace artlet::guest::a64 {
namespace {

bool net_result(Registers& r, int64_t rc) {
    if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
    r.x[0] = static_cast<uint64_t>(rc);
    return true;
}

int guest_to_host_af(int af) {
    switch (af) {
        case 0: return AF_UNSPEC;
        case 1: return AF_UNIX;
        case 2: return AF_INET;
        case 10: return AF_INET6;
        default: return -1;
    }
}

int host_to_guest_af(int af) {
    switch (af) {
        case AF_UNSPEC: return 0;
        case AF_UNIX: return 1;
        case AF_INET: return 2;
        case AF_INET6: return 10;
        default: return af;
    }
}

int translate_msg_flags(uint64_t gflags) {
    int hf = 0;
    if (gflags & 0x0001) hf |= MSG_OOB;
    if (gflags & 0x0002) hf |= MSG_PEEK;
    if (gflags & 0x0004) hf |= MSG_DONTROUTE;
    if (gflags & 0x0040) hf |= MSG_DONTWAIT;
    if (gflags & 0x0100) hf |= MSG_WAITALL;
    // Linux MSG_NOSIGNAL (0x4000) is honored via SO_NOSIGPIPE on socket creation/accept.
    return hf;
}

void apply_socket_flags(int fd, uint64_t gtype_or_flags) {
    if (gtype_or_flags & 0x800) fcntl(fd, F_SETFL, O_NONBLOCK);
    if (gtype_or_flags & 0x80000) fcntl(fd, F_SETFD, FD_CLOEXEC);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
}

bool guest_to_host_sockaddr(const void* g_raw, socklen_t g_len,
                            sockaddr_storage* out, socklen_t* out_len) {
    if (!g_raw || g_len < 2) {
        errno = EINVAL;
        return false;
    }
    uint16_t g_fam = 0;
    std::memcpy(&g_fam, g_raw, sizeof(g_fam));
    std::memset(out, 0, sizeof(*out));
    if (g_fam == 2) {  // AF_INET
        if (g_len < sizeof(sockaddr_in)) {
            errno = EINVAL;
            return false;
        }
        auto* sin = reinterpret_cast<sockaddr_in*>(out);
        std::memcpy(sin, g_raw, sizeof(sockaddr_in));
        sin->sin_len = sizeof(sockaddr_in);
        sin->sin_family = AF_INET;
        *out_len = sizeof(sockaddr_in);
        return true;
    }
    if (g_fam == 10) {  // AF_INET6
        if (g_len < sizeof(sockaddr_in6)) {
            errno = EINVAL;
            return false;
        }
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(out);
        std::memcpy(sin6, g_raw, sizeof(sockaddr_in6));
        sin6->sin6_len = sizeof(sockaddr_in6);
        sin6->sin6_family = AF_INET6;
        *out_len = sizeof(sockaddr_in6);
        return true;
    }
    if (g_fam == 1) {  // AF_UNIX
        if (g_len <= 2) {
            errno = EINVAL;
            return false;
        }
        const auto* bytes = static_cast<const uint8_t*>(g_raw);
        if (bytes[2] == 0) {
            // Linux abstract Unix namespace has no Darwin equivalent.
            errno = EAFNOSUPPORT;
            return false;
        }
        auto* sun = reinterpret_cast<sockaddr_un*>(out);
        const size_t avail = std::min<size_t>(g_len - 2, sizeof(sun->sun_path) - 1);
        const size_t plen = strnlen(reinterpret_cast<const char*>(bytes + 2), avail);
        sun->sun_family = AF_UNIX;
        std::memcpy(sun->sun_path, bytes + 2, plen);
        sun->sun_path[plen] = '\0';
        const size_t total = offsetof(sockaddr_un, sun_path) + plen + 1;
        sun->sun_len = static_cast<uint8_t>(total);
        *out_len = static_cast<socklen_t>(total);
        return true;
    }
    if (g_fam == 0) {  // AF_UNSPEC
        out->ss_len = 2;
        out->ss_family = AF_UNSPEC;
        *out_len = 2;
        return true;
    }
    errno = EAFNOSUPPORT;
    return false;
}

socklen_t host_to_guest_sockaddr_buf(const sockaddr* h_sa, socklen_t h_len,
                                     uint8_t* tmp, size_t tmp_cap) {
    std::memset(tmp, 0, tmp_cap);
    if (!h_sa || h_len < 2) return 0;
    if (h_sa->sa_family == AF_INET) {
        const socklen_t need = sizeof(sockaddr_in);
        std::memcpy(tmp, h_sa, std::min<size_t>(need, tmp_cap));
        uint16_t fam = 2;
        std::memcpy(tmp, &fam, sizeof(fam));
        return need;
    }
    if (h_sa->sa_family == AF_INET6) {
        const socklen_t need = sizeof(sockaddr_in6);
        std::memcpy(tmp, h_sa, std::min<size_t>(need, tmp_cap));
        uint16_t fam = 10;
        std::memcpy(tmp, &fam, sizeof(fam));
        return need;
    }
    if (h_sa->sa_family == AF_UNIX) {
        const auto* sun = reinterpret_cast<const sockaddr_un*>(h_sa);
        const size_t max_src = h_len > offsetof(sockaddr_un, sun_path)
            ? std::min<size_t>(h_len - offsetof(sockaddr_un, sun_path), sizeof(sun->sun_path))
            : 0;
        const size_t plen = std::min<size_t>(strnlen(sun->sun_path, max_src), 107);
        uint16_t fam = 1;
        std::memcpy(tmp, &fam, sizeof(fam));
        if (plen > 0) std::memcpy(tmp + 2, sun->sun_path, plen);
        tmp[2 + plen] = '\0';
        return static_cast<socklen_t>(2 + plen + 1);
    }
    uint16_t fam = static_cast<uint16_t>(host_to_guest_af(h_sa->sa_family));
    std::memcpy(tmp, &fam, sizeof(fam));
    return 2;
}

void write_guest_sockaddr(const sockaddr_storage& h, socklen_t h_len,
                          void* g_out, socklen_t* g_len_io) {
    if (!g_out || !g_len_io) return;
    uint8_t tmp[128]{};
    const socklen_t needed = host_to_guest_sockaddr_buf(
        reinterpret_cast<const sockaddr*>(&h), h_len, tmp, sizeof(tmp));
    const socklen_t to_copy = std::min(needed, *g_len_io);
    if (to_copy > 0) std::memcpy(g_out, tmp, to_copy);
    *g_len_io = needed;
}

int translate_sockopt(int g_level, int g_opt, int* h_level, int* h_opt,
                      bool* is_timeval, bool* is_so_error) {
    *is_timeval = false;
    *is_so_error = false;
    if (g_level == 1) {  // Linux SOL_SOCKET
        *h_level = SOL_SOCKET;
        switch (g_opt) {
            case 2: *h_opt = SO_REUSEADDR; return 0;
            case 3: *h_opt = SO_TYPE; return 0;
            case 4: *h_opt = SO_ERROR; *is_so_error = true; return 0;
            case 6: *h_opt = SO_BROADCAST; return 0;
            case 7: *h_opt = SO_SNDBUF; return 0;
            case 8: *h_opt = SO_RCVBUF; return 0;
            case 9: *h_opt = SO_KEEPALIVE; return 0;
            case 13: *h_opt = SO_LINGER; return 0;
            case 15: *h_opt = SO_REUSEPORT; return 0;
            case 20: *h_opt = SO_RCVTIMEO; *is_timeval = true; return 0;
            case 21: *h_opt = SO_SNDTIMEO; *is_timeval = true; return 0;
            case 30: *h_opt = SO_ACCEPTCONN; return 0;
            default: return -1;
        }
    }
    if (g_level == IPPROTO_TCP) {
        *h_level = IPPROTO_TCP;
        switch (g_opt) {
            case 1: *h_opt = TCP_NODELAY; return 0;
            case 4: *h_opt = TCP_KEEPALIVE; return 0;
            case 5: *h_opt = TCP_KEEPINTVL; return 0;
            case 6: *h_opt = TCP_KEEPCNT; return 0;
            default: return -1;
        }
    }
    if (g_level == IPPROTO_IP) {
        *h_level = IPPROTO_IP;
        switch (g_opt) {
            case 1: *h_opt = IP_TOS; return 0;
            case 2: *h_opt = IP_TTL; return 0;
            case 33: *h_opt = IP_MULTICAST_TTL; return 0;
            case 34: *h_opt = IP_MULTICAST_LOOP; return 0;
            default: return -1;
        }
    }
    if (g_level == IPPROTO_IPV6) {
        *h_level = IPPROTO_IPV6;
        switch (g_opt) {
            case 26: *h_opt = IPV6_V6ONLY; return 0;
            default: return -1;
        }
    }
    return -1;
}

struct BionicMmsghdr {
    BionicMsghdr msg_hdr;
    uint32_t msg_len;
    uint32_t _pad;
};
static_assert(sizeof(BionicMmsghdr) == 64);

// Darwin has no AF_UNIX SOCK_SEQPACKET. An unnamed datagram pair preserves
// local message boundaries and SCM_RIGHTS. Track only pairs created here,
// never assign this process's credentials to an external Unix peer.
struct LocalEndpoint {
    uint64_t id;
    uint64_t peer;
    bool passcred;
};
std::mutex endpoints_mu;
std::unordered_map<int, std::shared_ptr<LocalEndpoint>> endpoints;

uint64_t socket_id(int fd, uint64_t* peer = nullptr) {
    socket_fdinfo info{};
    if (proc_pidfdinfo(getpid(), fd, PROC_PIDFDSOCKETINFO, &info, sizeof(info)) != sizeof(info)
        || info.psi.soi_kind != SOCKINFO_UN) return 0;
    if (peer) *peer = info.psi.soi_proto.pri_un.unsi_conn_so;
    return info.psi.soi_so;
}

int local_pair(int type, int protocol, int* pair) {
    if (type != SOCK_SEQPACKET) return resource_limits::socket_pair(AF_UNIX, type, protocol, pair);
    if (resource_limits::socket_pair(AF_UNIX, SOCK_DGRAM, protocol, pair)) return -1;
    const auto a = socket_id(pair[0]), b = socket_id(pair[1]);
    if (a && b) {
        std::lock_guard lock(endpoints_mu);
        endpoints[pair[0]] = std::make_shared<LocalEndpoint>(LocalEndpoint{a, b, false});
        endpoints[pair[1]] = std::make_shared<LocalEndpoint>(LocalEndpoint{b, a, false});
    }
    return 0;
}

bool local_option(int fd, int& value, bool set, bool type = false) {
    std::lock_guard lock(endpoints_mu);
    auto it = endpoints.find(fd);
    if (it == endpoints.end()) return false;
    uint64_t peer = 0;
    auto& endpoint = *it->second;
    if (socket_id(fd, &peer) != endpoint.id || endpoint.peer != peer) return false;
    if (set) endpoint.passcred = value != 0;
    else value = type ? SOCK_SEQPACKET : int(endpoint.passcred);
    return true;
}

int do_setsockopt(int fd, int g_level, int g_opt, const void* val, socklen_t len) {
    if (g_level == 1 && g_opt == 16 && val && len >= sizeof(int)) { // SO_PASSCRED
        int on;
        std::memcpy(&on, val, sizeof(on));
        if (local_option(fd, on, true)) return 0;
    }
    int h_level = 0, h_opt = 0;
    bool is_tv = false, is_err = false;
    if (translate_sockopt(g_level, g_opt, &h_level, &h_opt, &is_tv, &is_err) != 0) {
        errno = ENOPROTOOPT;
        return -1;
    }
    if (is_tv) {
        if (!val || len < 16) { errno = EINVAL; return -1; }
        const auto* gtv = static_cast<const int64_t*>(val);
        timeval htv{static_cast<time_t>(gtv[0]), static_cast<suseconds_t>(gtv[1])};
        return ::setsockopt(fd, h_level, h_opt, &htv, sizeof(htv));
    }
    return ::setsockopt(fd, h_level, h_opt, val, len);
}

int do_getsockopt(int fd, int g_level, int g_opt, void* val, socklen_t* g_len) {
    if (g_level == 1 && (g_opt == 16 || g_opt == 3) && val && g_len) {
        int value;
        if (local_option(fd, value, false, g_opt == 3)) {
            *g_len = std::min<socklen_t>(*g_len, sizeof(value));
            std::memcpy(val, &value, *g_len);
            return 0;
        }
    }
    int h_level = 0, h_opt = 0;
    bool is_tv = false, is_err = false;
    if (translate_sockopt(g_level, g_opt, &h_level, &h_opt, &is_tv, &is_err) != 0) {
        errno = ENOPROTOOPT;
        return -1;
    }
    if (!val || !g_len) { errno = EFAULT; return -1; }
    if (is_tv) {
        timeval htv{};
        socklen_t hlen = sizeof(htv);
        const int rc = ::getsockopt(fd, h_level, h_opt, &htv, &hlen);
        if (rc == 0) {
            int64_t gtv[2] = {static_cast<int64_t>(htv.tv_sec), static_cast<int64_t>(htv.tv_usec)};
            const socklen_t to_copy = std::min<socklen_t>(sizeof(gtv), *g_len);
            std::memcpy(val, gtv, to_copy);
            *g_len = sizeof(gtv);
        }
        return rc;
    }
    const int rc = ::getsockopt(fd, h_level, h_opt, val, g_len);
    if (rc == 0 && is_err && *g_len >= sizeof(int)) {
        int err_val = 0;
        std::memcpy(&err_val, val, sizeof(err_val));
        err_val = darwin_to_linux_errno(err_val);
        std::memcpy(val, &err_val, sizeof(err_val));
    }
    return rc;
}

// Darwin rejects an explicit destination on a connected UDP socket, even
// when it names the current peer. Only drop a redundant destination. Never
// redirect a packet meant for a different endpoint to the connected peer.
bool same_datagram_peer(int fd, const sockaddr_storage& dest) {
    if (dest.ss_family != AF_INET && dest.ss_family != AF_INET6) return false;
    int type = 0;
    socklen_t size = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_DGRAM) return false;
    sockaddr_storage peer{};
    size = sizeof(peer);
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size) ||
        peer.ss_family != dest.ss_family) return false;
    if (dest.ss_family == AF_INET) {
        const auto& a = reinterpret_cast<const sockaddr_in&>(peer);
        const auto& b = reinterpret_cast<const sockaddr_in&>(dest);
        return size >= sizeof(a) && a.sin_port == b.sin_port &&
               a.sin_addr.s_addr == b.sin_addr.s_addr;
    }
    const auto& a = reinterpret_cast<const sockaddr_in6&>(peer);
    const auto& b = reinterpret_cast<const sockaddr_in6&>(dest);
    return size >= sizeof(a) && a.sin6_port == b.sin6_port &&
           a.sin6_scope_id == b.sin6_scope_id && IN6_ARE_ADDR_EQUAL(&a.sin6_addr, &b.sin6_addr);
}

bool retry_datagram(int fd, const sockaddr_storage& dest) {
    if (errno != EISCONN) return false;
    const bool retry = same_datagram_peer(fd, dest);
    if (std::getenv("ARTLET_TRACE_SYSCALLS"))
        std::fprintf(stderr, "[syscall] datagram EISCONN fd=%d same_peer=%d\n", fd, retry);
    errno = EISCONN;
    return retry;
}

ssize_t do_sendto(int fd, const void* data, size_t size, uint64_t gflags,
                  const void* address, socklen_t length) {
    const int flags = translate_msg_flags(gflags);
    if (!address || !length) return ::send(fd, data, size, flags);
    sockaddr_storage dest{};
    socklen_t slen = 0;
    if (!guest_to_host_sockaddr(address, length, &dest, &slen)) return -1;
    const auto rc = ::sendto(fd, data, size, flags, reinterpret_cast<const sockaddr*>(&dest), slen);
    if (rc < 0 && retry_datagram(fd, dest)) return ::send(fd, data, size, flags);
    return rc;
}

ssize_t do_sendmsg(int fd, const BionicMsghdr* g_msg, uint64_t gflags) {
    if (!g_msg) { errno = EFAULT; return -1; }
    msghdr h_msg{};
    sockaddr_storage ss{};
    socklen_t slen = 0;
    if (g_msg->msg_name && g_msg->msg_namelen > 0) {
        if (!guest_to_host_sockaddr(g_msg->msg_name, g_msg->msg_namelen, &ss, &slen)) return -1;
        h_msg.msg_name = &ss;
        h_msg.msg_namelen = slen;
    }
    h_msg.msg_iov = reinterpret_cast<iovec*>(g_msg->msg_iov);
    h_msg.msg_iovlen = static_cast<int>(g_msg->msg_iovlen);
    std::vector<uint8_t> h_ctrl;
    if (g_msg->msg_control && g_msg->msg_controllen >= sizeof(BionicCmsghdr)) {
        const auto* base = static_cast<const uint8_t*>(g_msg->msg_control);
        size_t off = 0;
        while (off + sizeof(BionicCmsghdr) <= g_msg->msg_controllen) {
            const auto* gc = reinterpret_cast<const BionicCmsghdr*>(base + off);
            if (gc->cmsg_len < sizeof(BionicCmsghdr) || gc->cmsg_len > g_msg->msg_controllen - off) break;
            const size_t data_len = gc->cmsg_len - sizeof(BionicCmsghdr);
            const size_t space = CMSG_SPACE(static_cast<unsigned>(data_len));
            const size_t pos = h_ctrl.size();
            h_ctrl.resize(pos + space, 0);
            auto* hc = reinterpret_cast<cmsghdr*>(h_ctrl.data() + pos);
            hc->cmsg_len = static_cast<socklen_t>(CMSG_LEN(static_cast<unsigned>(data_len)));
            hc->cmsg_level = (gc->cmsg_level == 1) ? SOL_SOCKET : gc->cmsg_level;
            hc->cmsg_type = (gc->cmsg_level == 1 && gc->cmsg_type == 1) ? SCM_RIGHTS : gc->cmsg_type;
            if (data_len > 0) {
                std::memcpy(CMSG_DATA(hc), base + off + sizeof(BionicCmsghdr), data_len);
            }
            const size_t aligned = (gc->cmsg_len + sizeof(long) - 1) & ~(sizeof(long) - 1);
            if (aligned == 0 || aligned > g_msg->msg_controllen - off) break;
            off += aligned;
        }
        if (!h_ctrl.empty()) {
            h_msg.msg_control = h_ctrl.data();
            h_msg.msg_controllen = static_cast<socklen_t>(h_ctrl.size());
        }
    }
    const int flags = translate_msg_flags(gflags);
    const auto rc = ::sendmsg(fd, &h_msg, flags);
    if (rc < 0 && h_msg.msg_name && retry_datagram(fd, ss)) {
        h_msg.msg_name = nullptr;
        h_msg.msg_namelen = 0;
        return ::sendmsg(fd, &h_msg, flags);
    }
    return rc;
}

ssize_t do_recvmsg(int fd, BionicMsghdr* g_msg, uint64_t gflags) {
    if (!g_msg) { errno = EFAULT; return -1; }
    msghdr h_msg{};
    sockaddr_storage ss{};
    if (g_msg->msg_name && g_msg->msg_namelen > 0) {
        h_msg.msg_name = &ss;
        h_msg.msg_namelen = sizeof(ss);
    }
    h_msg.msg_iov = reinterpret_cast<iovec*>(g_msg->msg_iov);
    h_msg.msg_iovlen = static_cast<int>(g_msg->msg_iovlen);
    std::vector<uint8_t> h_ctrl;
    if (g_msg->msg_control && g_msg->msg_controllen > 0) {
        h_ctrl.resize(std::max<size_t>(g_msg->msg_controllen, 256), 0);
        h_msg.msg_control = h_ctrl.data();
        h_msg.msg_controllen = static_cast<socklen_t>(h_ctrl.size());
    }
    const ssize_t rc = ::recvmsg(fd, &h_msg, translate_msg_flags(gflags));
    if (rc < 0) return rc;
    if (g_msg->msg_name && g_msg->msg_namelen > 0) {
        socklen_t gl = g_msg->msg_namelen;
        write_guest_sockaddr(ss, h_msg.msg_namelen, g_msg->msg_name, &gl);
        g_msg->msg_namelen = gl;
    }
    int g_out_flags = 0;
    if (h_msg.msg_flags & MSG_OOB) g_out_flags |= 0x0001;
    if (h_msg.msg_flags & MSG_CTRUNC) g_out_flags |= 0x0008;
    if (h_msg.msg_flags & MSG_TRUNC) g_out_flags |= 0x0020;
    if (h_msg.msg_flags & MSG_EOR) g_out_flags |= 0x0080;
    g_msg->msg_flags = g_out_flags;
    if (g_msg->msg_control && g_msg->msg_controllen > 0) {
        auto* dst = static_cast<uint8_t*>(g_msg->msg_control);
        size_t out_off = 0;
        for (cmsghdr* hc = CMSG_FIRSTHDR(&h_msg); hc; hc = CMSG_NXTHDR(&h_msg, hc)) {
            const size_t hdr_sz = static_cast<size_t>(CMSG_DATA(hc) - reinterpret_cast<unsigned char*>(hc));
            const size_t data_len = hc->cmsg_len > hdr_sz ? (hc->cmsg_len - hdr_sz) : 0;
            const size_t g_len = sizeof(BionicCmsghdr) + data_len;
            const size_t g_space = (g_len + sizeof(long) - 1) & ~(sizeof(long) - 1);
            if (out_off + g_space > g_msg->msg_controllen) {
                g_msg->msg_flags |= 0x0008;  // MSG_CTRUNC
                break;
            }
            auto* gc = reinterpret_cast<BionicCmsghdr*>(dst + out_off);
            std::memset(gc, 0, g_space);
            gc->cmsg_len = g_len;
            gc->cmsg_level = (hc->cmsg_level == SOL_SOCKET) ? 1 : hc->cmsg_level;
            gc->cmsg_type = (hc->cmsg_level == SOL_SOCKET && hc->cmsg_type == SCM_RIGHTS) ? 1 : hc->cmsg_type;
            if (data_len > 0) std::memcpy(dst + out_off + sizeof(BionicCmsghdr), CMSG_DATA(hc), data_len);
            out_off += g_space;
        }
        int passcred = 0;
        if (local_option(fd, passcred, false) && passcred) {
            const uint32_t cred[] = {static_cast<uint32_t>(getpid()), rewriter_logical_uid(),
                                     rewriter_logical_uid()};
            const size_t len = sizeof(BionicCmsghdr) + sizeof(cred);
            const size_t space = (len + 7) & ~size_t(7);
            if (out_off + len <= g_msg->msg_controllen) {
                const BionicCmsghdr header{len, 1, 2}; // SOL_SOCKET, SCM_CREDENTIALS
                std::memcpy(dst + out_off, &header, sizeof(header));
                std::memcpy(dst + out_off + sizeof(header), cred, sizeof(cred));
                out_off = std::min<size_t>(g_msg->msg_controllen, out_off + space);
            } else {
                g_msg->msg_flags |= 0x0008;
            }
        }
        g_msg->msg_controllen = out_off;
    }
    return rc;
}

int do_sendmmsg(int fd, BionicMmsghdr* vec, unsigned vlen, uint64_t gflags) {
    if (!vec && vlen > 0) { errno = EFAULT; return -1; }
    unsigned sent = 0;
    for (; sent < vlen; ++sent) {
        const ssize_t n = do_sendmsg(fd, &vec[sent].msg_hdr, gflags);
        if (n < 0) return sent > 0 ? static_cast<int>(sent) : -1;
        vec[sent].msg_len = static_cast<uint32_t>(n);
    }
    return static_cast<int>(sent);
}

int do_recvmmsg(int fd, BionicMmsghdr* vec, unsigned vlen, uint64_t gflags) {
    if (!vec && vlen > 0) { errno = EFAULT; return -1; }
    unsigned recvd = 0;
    for (; recvd < vlen; ++recvd) {
        const uint64_t f = (recvd > 0) ? (gflags | 0x0040) : gflags;  // MSG_DONTWAIT after first
        const ssize_t n = do_recvmsg(fd, &vec[recvd].msg_hdr, f);
        if (n < 0) return recvd > 0 ? static_cast<int>(recvd) : -1;
        vec[recvd].msg_len = static_cast<uint32_t>(n);
    }
    return static_cast<int>(recvd);
}

}  // namespace

void update_local_socket_alias(int source, int target) {
    if (target < 0 || source == target) return;
    std::lock_guard lock(endpoints_mu);
    auto it = endpoints.find(source);
    if (it == endpoints.end()) endpoints.erase(target);
    else endpoints[target] = it->second;
}

std::optional<int64_t> net_syscall(uint64_t number, const uint64_t* args) {
    auto sys_rc = [](int64_t rc) -> int64_t {
        return rc < 0 ? -static_cast<int64_t>(darwin_to_linux_errno(errno)) : rc;
    };
    switch (number) {
        case 72: // __NR_pselect6
            return sys_rc(arm64_pselect(static_cast<int>(args[0]), reinterpret_cast<fd_set*>(args[1]),
                reinterpret_cast<fd_set*>(args[2]), reinterpret_cast<fd_set*>(args[3]),
                reinterpret_cast<const timespec*>(args[4]), reinterpret_cast<const void*>(args[5]), true));
        case 198: {  // __NR_socket
            const int h_af = guest_to_host_af(static_cast<int>(args[0]));
            if (h_af < 0) return -static_cast<int64_t>(darwin_to_linux_errno(EAFNOSUPPORT));
            const uint64_t gtype = args[1];
            const int fd = resource_limits::make_socket(h_af, static_cast<int>(gtype & 0x0f),
                                                        static_cast<int>(args[2]));
            if (fd >= 0) apply_socket_flags(fd, gtype);
            return sys_rc(fd);
        }
        case 199: {  // __NR_socketpair
            const int h_af = guest_to_host_af(static_cast<int>(args[0]));
            if (h_af != AF_UNIX) return -static_cast<int64_t>(darwin_to_linux_errno(EAFNOSUPPORT));
            auto* pair = reinterpret_cast<int*>(args[3]);
            if (!pair) return -static_cast<int64_t>(darwin_to_linux_errno(EFAULT));
            const uint64_t gtype = args[1];
            const int rc = local_pair(static_cast<int>(gtype & 0x0f), static_cast<int>(args[2]), pair);
            if (rc == 0) {
                apply_socket_flags(pair[0], gtype);
                apply_socket_flags(pair[1], gtype);
            }
            return sys_rc(rc);
        }
        case 200: {  // __NR_bind
            sockaddr_storage ss{};
            socklen_t slen = 0;
            if (!guest_to_host_sockaddr(reinterpret_cast<const void*>(args[1]),
                                        static_cast<socklen_t>(args[2]), &ss, &slen)) {
                return sys_rc(-1);
            }
            return sys_rc(bind(static_cast<int>(args[0]),
                               reinterpret_cast<const sockaddr*>(&ss), slen));
        }
        case 201:  // __NR_listen
            return sys_rc(listen(static_cast<int>(args[0]), static_cast<int>(args[1])));
        case 202:  // __NR_accept
        case 242: {  // __NR_accept4
            sockaddr_storage ss{};
            socklen_t slen = sizeof(ss);
            const bool want_addr = args[1] != 0 && args[2] != 0;
            const int fd = resource_limits::accept_connection(
                static_cast<int>(args[0]),
                want_addr ? reinterpret_cast<sockaddr*>(&ss) : nullptr,
                want_addr ? &slen : nullptr);
            if (fd >= 0) {
                apply_socket_flags(fd, number == 242 ? args[3] : 0);
                if (want_addr) {
                    write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(args[1]),
                                         reinterpret_cast<socklen_t*>(args[2]));
                }
            }
            return sys_rc(fd);
        }
        case 203: {  // __NR_connect
            sockaddr_storage ss{};
            socklen_t slen = 0;
            if (!guest_to_host_sockaddr(reinterpret_cast<const void*>(args[1]),
                                        static_cast<socklen_t>(args[2]), &ss, &slen)) {
                return sys_rc(-1);
            }
            return sys_rc(connect(static_cast<int>(args[0]),
                                  reinterpret_cast<const sockaddr*>(&ss), slen));
        }
        case 204:  // __NR_getsockname
        case 205: {  // __NR_getpeername
            sockaddr_storage ss{};
            socklen_t slen = sizeof(ss);
            const int rc = (number == 204)
                ? getsockname(static_cast<int>(args[0]), reinterpret_cast<sockaddr*>(&ss), &slen)
                : getpeername(static_cast<int>(args[0]), reinterpret_cast<sockaddr*>(&ss), &slen);
            if (rc == 0) {
                write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(args[1]),
                                     reinterpret_cast<socklen_t*>(args[2]));
            }
            return sys_rc(rc);
        }
        case 206:  // __NR_sendto
            return sys_rc(do_sendto(static_cast<int>(args[0]), reinterpret_cast<const void*>(args[1]),
                                    args[2], args[3], reinterpret_cast<const void*>(args[4]),
                                    static_cast<socklen_t>(args[5])));
        case 207: {  // __NR_recvfrom
            sockaddr_storage ss{};
            socklen_t slen = sizeof(ss);
            const bool want_src = args[4] != 0 && args[5] != 0;
            const ssize_t rc = recvfrom(static_cast<int>(args[0]), reinterpret_cast<void*>(args[1]),
                                        args[2], translate_msg_flags(args[3]),
                                        want_src ? reinterpret_cast<sockaddr*>(&ss) : nullptr,
                                        want_src ? &slen : nullptr);
            if (rc >= 0 && want_src) {
                write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(args[4]),
                                     reinterpret_cast<socklen_t*>(args[5]));
            }
            return sys_rc(rc);
        }
        case 208:  // __NR_setsockopt
            return sys_rc(do_setsockopt(static_cast<int>(args[0]), static_cast<int>(args[1]),
                                        static_cast<int>(args[2]),
                                        reinterpret_cast<const void*>(args[3]),
                                        static_cast<socklen_t>(args[4])));
        case 209:  // __NR_getsockopt
            return sys_rc(do_getsockopt(static_cast<int>(args[0]), static_cast<int>(args[1]),
                                        static_cast<int>(args[2]),
                                        reinterpret_cast<void*>(args[3]),
                                        reinterpret_cast<socklen_t*>(args[4])));
        case 210:  // __NR_shutdown
            return sys_rc(shutdown(static_cast<int>(args[0]), static_cast<int>(args[1])));
        case 211:  // __NR_sendmsg
            return sys_rc(do_sendmsg(static_cast<int>(args[0]),
                                     reinterpret_cast<const BionicMsghdr*>(args[1]), args[2]));
        case 212:  // __NR_recvmsg
            return sys_rc(do_recvmsg(static_cast<int>(args[0]),
                                     reinterpret_cast<BionicMsghdr*>(args[1]), args[2]));
        case 243:  // __NR_recvmmsg
            return sys_rc(do_recvmmsg(static_cast<int>(args[0]),
                                      reinterpret_cast<BionicMmsghdr*>(args[1]),
                                      static_cast<unsigned>(args[2]), args[3]));
        case 269:  // __NR_sendmmsg
            return sys_rc(do_sendmmsg(static_cast<int>(args[0]),
                                      reinterpret_cast<BionicMmsghdr*>(args[1]),
                                      static_cast<unsigned>(args[2]), args[3]));
        default:
            return std::nullopt;
    }
}

void install_net(Rewriter& engine, Imports& imports) {
    auto bind_fn = [&](const char* name, Import fn) {
        imports[name] = engine.add_import(std::move(fn));
    };

    bind_fn("socket", [](Registers& r, std::string&) {
        const int h_af = guest_to_host_af(static_cast<int>(r.x[0]));
        if (h_af < 0) { errno = EAFNOSUPPORT; return net_result(r, -1); }
        const uint64_t gtype = r.x[1];
        const int sock_type = static_cast<int>(gtype & 0x0f);
        const int fd = resource_limits::make_socket(h_af, sock_type, static_cast<int>(r.x[2]));
        if (fd >= 0) apply_socket_flags(fd, gtype);
        return net_result(r, fd);
    });

    bind_fn("socketpair", [](Registers& r, std::string&) {
        const int h_af = guest_to_host_af(static_cast<int>(r.x[0]));
        if (h_af != AF_UNIX) { errno = EAFNOSUPPORT; return net_result(r, -1); }
        const uint64_t gtype = r.x[1];
        auto* pair = reinterpret_cast<int*>(r.x[3]);
        const int rc = local_pair(static_cast<int>(gtype & 0x0f), static_cast<int>(r.x[2]), pair);
        if (rc == 0) {
            apply_socket_flags(pair[0], gtype);
            apply_socket_flags(pair[1], gtype);
        }
        return net_result(r, rc);
    });

    bind_fn("connect", [](Registers& r, std::string&) {
        sockaddr_storage ss{};
        socklen_t slen = 0;
        if (!guest_to_host_sockaddr(reinterpret_cast<const void*>(r.x[1]),
                                    static_cast<socklen_t>(r.x[2]), &ss, &slen)) {
            return net_result(r, -1);
        }
        return net_result(r, connect(static_cast<int>(r.x[0]),
                                     reinterpret_cast<const sockaddr*>(&ss), slen));
    });

    bind_fn("bind", [](Registers& r, std::string&) {
        sockaddr_storage ss{};
        socklen_t slen = 0;
        if (!guest_to_host_sockaddr(reinterpret_cast<const void*>(r.x[1]),
                                    static_cast<socklen_t>(r.x[2]), &ss, &slen)) {
            return net_result(r, -1);
        }
        return net_result(r, bind(static_cast<int>(r.x[0]),
                                  reinterpret_cast<const sockaddr*>(&ss), slen));
    });

    bind_fn("listen", [](Registers& r, std::string&) {
        return net_result(r, listen(static_cast<int>(r.x[0]), static_cast<int>(r.x[1])));
    });

    auto accept_impl = [](Registers& r, bool with_flags) {
        sockaddr_storage ss{};
        socklen_t slen = sizeof(ss);
        const bool want_addr = r.x[1] != 0 && r.x[2] != 0;
        const int fd = resource_limits::accept_connection(static_cast<int>(r.x[0]),
                              want_addr ? reinterpret_cast<sockaddr*>(&ss) : nullptr,
                              want_addr ? &slen : nullptr);
        if (fd >= 0) {
            apply_socket_flags(fd, with_flags ? r.x[3] : 0);
            if (want_addr) {
                write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(r.x[1]),
                                     reinterpret_cast<socklen_t*>(r.x[2]));
            }
        }
        return net_result(r, fd);
    };
    bind_fn("accept", [accept_impl](Registers& r, std::string&) { return accept_impl(r, false); });
    bind_fn("accept4", [accept_impl](Registers& r, std::string&) { return accept_impl(r, true); });

    bind_fn("shutdown", [](Registers& r, std::string&) {
        return net_result(r, shutdown(static_cast<int>(r.x[0]), static_cast<int>(r.x[1])));
    });

    bind_fn("send", [](Registers& r, std::string&) {
        return net_result(r, send(static_cast<int>(r.x[0]), reinterpret_cast<const void*>(r.x[1]),
                                  r.x[2], translate_msg_flags(r.x[3])));
    });

    bind_fn("recv", [](Registers& r, std::string&) {
        return net_result(r, recv(static_cast<int>(r.x[0]), reinterpret_cast<void*>(r.x[1]),
                                  r.x[2], translate_msg_flags(r.x[3])));
    });

    bind_fn("sendto", [](Registers& r, std::string&) {
        return net_result(r, do_sendto(static_cast<int>(r.x[0]), reinterpret_cast<const void*>(r.x[1]),
                                       r.x[2], r.x[3], reinterpret_cast<const void*>(r.x[4]),
                                       static_cast<socklen_t>(r.x[5])));
    });
    bind_fn("__sendto_chk", [](Registers& r, std::string& error) {
        if (r.x[2] > r.x[3]) { error = "sendto exceeds buffer"; return false; }
        return net_result(r, do_sendto(static_cast<int>(r.x[0]), reinterpret_cast<const void*>(r.x[1]),
                                       r.x[2], r.x[4], reinterpret_cast<const void*>(r.x[5]),
                                       static_cast<socklen_t>(r.x[6])));
    });
    bind_fn("__recvfrom_chk", [](Registers& r, std::string& error) {
        if (r.x[2] > r.x[3]) { error = "recvfrom exceeds buffer"; return false; }
        sockaddr_storage ss{};
        socklen_t slen = sizeof(ss);
        const bool want_src = r.x[5] != 0 && r.x[6] != 0;
        const ssize_t rc = recvfrom(static_cast<int>(r.x[0]), reinterpret_cast<void*>(r.x[1]),
                                    r.x[2], translate_msg_flags(r.x[4]),
                                    want_src ? reinterpret_cast<sockaddr*>(&ss) : nullptr,
                                    want_src ? &slen : nullptr);
        if (rc >= 0 && want_src) {
            write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(r.x[5]),
                                 reinterpret_cast<socklen_t*>(r.x[6]));
        }
        return net_result(r, rc);
    });

    bind_fn("recvfrom", [](Registers& r, std::string&) {
        sockaddr_storage ss{};
        socklen_t slen = sizeof(ss);
        const bool want_src = r.x[4] != 0 && r.x[5] != 0;
        const ssize_t n = recvfrom(static_cast<int>(r.x[0]), reinterpret_cast<void*>(r.x[1]),
                                   r.x[2], translate_msg_flags(r.x[3]),
                                   want_src ? reinterpret_cast<sockaddr*>(&ss) : nullptr,
                                   want_src ? &slen : nullptr);
        if (n >= 0 && want_src) {
            write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(r.x[4]),
                                 reinterpret_cast<socklen_t*>(r.x[5]));
        }
        return net_result(r, n);
    });

    bind_fn("getsockname", [](Registers& r, std::string&) {
        sockaddr_storage ss{};
        socklen_t slen = sizeof(ss);
        const int rc = getsockname(static_cast<int>(r.x[0]),
                                   reinterpret_cast<sockaddr*>(&ss), &slen);
        if (rc == 0) {
            write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(r.x[1]),
                                 reinterpret_cast<socklen_t*>(r.x[2]));
        }
        return net_result(r, rc);
    });

    bind_fn("getpeername", [](Registers& r, std::string&) {
        sockaddr_storage ss{};
        socklen_t slen = sizeof(ss);
        const int rc = getpeername(static_cast<int>(r.x[0]),
                                   reinterpret_cast<sockaddr*>(&ss), &slen);
        if (rc == 0) {
            write_guest_sockaddr(ss, slen, reinterpret_cast<void*>(r.x[1]),
                                 reinterpret_cast<socklen_t*>(r.x[2]));
        }
        return net_result(r, rc);
    });

    bind_fn("setsockopt", [](Registers& r, std::string&) {
        return net_result(r, do_setsockopt(static_cast<int>(r.x[0]), static_cast<int>(r.x[1]),
                                           static_cast<int>(r.x[2]),
                                           reinterpret_cast<const void*>(r.x[3]),
                                           static_cast<socklen_t>(r.x[4])));
    });

    bind_fn("getsockopt", [](Registers& r, std::string&) {
        return net_result(r, do_getsockopt(static_cast<int>(r.x[0]), static_cast<int>(r.x[1]),
                                           static_cast<int>(r.x[2]),
                                           reinterpret_cast<void*>(r.x[3]),
                                           reinterpret_cast<socklen_t*>(r.x[4])));
    });

    bind_fn("select", [](Registers& r, std::string&) {
        timeval htv{};
        auto* gtv = reinterpret_cast<int64_t*>(r.x[4]);
        if (gtv) {
            htv.tv_sec = static_cast<time_t>(gtv[0]);
            htv.tv_usec = static_cast<suseconds_t>(gtv[1]);
        }
        const int rc = select(static_cast<int>(r.x[0]),
                              reinterpret_cast<fd_set*>(r.x[1]),
                              reinterpret_cast<fd_set*>(r.x[2]),
                              reinterpret_cast<fd_set*>(r.x[3]),
                              gtv ? &htv : nullptr);
        if (gtv && rc >= 0) {
            gtv[0] = static_cast<int64_t>(htv.tv_sec);
            gtv[1] = static_cast<int64_t>(htv.tv_usec);
        }
        return net_result(r, rc);
    });
    auto pselect_fn = [](Registers& r, std::string&) {
        const int rc = arm64_pselect(static_cast<int>(r.x[0]), reinterpret_cast<fd_set*>(r.x[1]),
            reinterpret_cast<fd_set*>(r.x[2]), reinterpret_cast<fd_set*>(r.x[3]),
            reinterpret_cast<const timespec*>(r.x[4]), reinterpret_cast<const void*>(r.x[5]), false);
        return net_result(r, rc);
    };
    bind_fn("pselect", pselect_fn);
    bind_fn("pselect64", pselect_fn);

    bind_fn("inet_pton", [](Registers& r, std::string&) {
        const int h_af = guest_to_host_af(static_cast<int>(r.x[0]));
        if (h_af != AF_INET && h_af != AF_INET6) {
            guest_errno = 97;  // Linux EAFNOSUPPORT
            r.x[0] = UINT64_MAX;
            return true;
        }
        const int rc = inet_pton(h_af, reinterpret_cast<const char*>(r.x[1]),
                                 reinterpret_cast<void*>(r.x[2]));
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<int64_t>(rc);
        return true;
    });

    bind_fn("inet_ntop", [](Registers& r, std::string&) {
        const int h_af = guest_to_host_af(static_cast<int>(r.x[0]));
        if (h_af != AF_INET && h_af != AF_INET6) {
            guest_errno = 97;  // Linux EAFNOSUPPORT
            r.x[0] = 0;
            return true;
        }
        const char* p = inet_ntop(h_af, reinterpret_cast<const void*>(r.x[1]),
                                  reinterpret_cast<char*>(r.x[2]),
                                  static_cast<socklen_t>(r.x[3]));
        if (!p) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = reinterpret_cast<uintptr_t>(p);
        return true;
    });

    bind_fn("inet_addr", [](Registers& r, std::string&) {
        r.x[0] = inet_addr(reinterpret_cast<const char*>(r.x[0]));
        return true;
    });

    bind_fn("if_nametoindex", [](Registers& r, std::string&) {
        r.x[0] = if_nametoindex(reinterpret_cast<const char*>(r.x[0]));
        return true;
    });

    bind_fn("if_indextoname", [](Registers& r, std::string&) {
        char* p = if_indextoname(static_cast<unsigned int>(r.x[0]), reinterpret_cast<char*>(r.x[1]));
        if (!p) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = reinterpret_cast<uintptr_t>(p);
        return true;
    });

    bind_fn("sendmsg", [](Registers& r, std::string&) {
        return net_result(r, do_sendmsg(static_cast<int>(r.x[0]),
                                        reinterpret_cast<const BionicMsghdr*>(r.x[1]), r.x[2]));
    });

    bind_fn("recvmsg", [](Registers& r, std::string&) {
        return net_result(r, do_recvmsg(static_cast<int>(r.x[0]),
                                        reinterpret_cast<BionicMsghdr*>(r.x[1]), r.x[2]));
    });

    bind_fn("sendmmsg", [](Registers& r, std::string&) {
        return net_result(r, do_sendmmsg(static_cast<int>(r.x[0]),
                                         reinterpret_cast<BionicMmsghdr*>(r.x[1]),
                                         static_cast<unsigned>(r.x[2]), r.x[3]));
    });

    bind_fn("recvmmsg", [](Registers& r, std::string&) {
        return net_result(r, do_recvmmsg(static_cast<int>(r.x[0]),
                                         reinterpret_cast<BionicMmsghdr*>(r.x[1]),
                                         static_cast<unsigned>(r.x[2]), r.x[3]));
    });

    bind_fn("sendfile", [](Registers& r, std::string&) {
        const int out_fd = static_cast<int>(r.x[0]);
        const int in_fd = static_cast<int>(r.x[1]);
        auto* offset_ptr = reinterpret_cast<off_t*>(r.x[2]);
        size_t remaining = static_cast<size_t>(r.x[3]);
        uint8_t buf[16384];
        ssize_t total = 0;
        off_t cur_off = offset_ptr ? *offset_ptr : 0;
        while (remaining > 0) {
            const size_t chunk = std::min(remaining, sizeof(buf));
            const ssize_t rd = offset_ptr ? ::pread(in_fd, buf, chunk, cur_off)
                                          : ::read(in_fd, buf, chunk);
            if (rd < 0) return total > 0 ? net_result(r, total) : net_result(r, -1);
            if (rd == 0) break;
            size_t written = 0;
            while (written < static_cast<size_t>(rd)) {
                const ssize_t wr = ::write(out_fd, buf + written, static_cast<size_t>(rd) - written);
                if (wr < 0) {
                    if (offset_ptr) *offset_ptr = cur_off;
                    return total > 0 ? net_result(r, total) : net_result(r, -1);
                }
                written += static_cast<size_t>(wr);
                cur_off += wr;
                total += wr;
            }
            remaining -= static_cast<size_t>(rd);
        }
        if (offset_ptr) *offset_ptr = cur_off;
        return net_result(r, total);
    });
    imports["sendfile64"] = imports.at("sendfile");

    struct BionicIfaddrs {
        BionicIfaddrs* ifa_next;
        char* ifa_name;
        uint32_t ifa_flags;
        uint32_t _pad;
        void* ifa_addr;
        void* ifa_netmask;
        void* ifa_ifu;
        void* ifa_data;
    };
    static_assert(sizeof(BionicIfaddrs) == 56);
    auto alloc_guest_sa = [](const sockaddr* sa) -> void* {
        if (!sa) return nullptr;
        if (sa->sa_family != AF_INET && sa->sa_family != AF_INET6) return nullptr;
        uint8_t tmp[128]{};
        const socklen_t hlen = sa->sa_len ? static_cast<socklen_t>(sa->sa_len)
                                          : static_cast<socklen_t>(sa->sa_family == AF_INET
                                                ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
        const socklen_t glen = host_to_guest_sockaddr_buf(sa, hlen, tmp, sizeof(tmp));
        if (glen == 0) return nullptr;
        void* mem = std::calloc(1, glen);
        if (mem) std::memcpy(mem, tmp, glen);
        return mem;
    };
    bind_fn("getifaddrs", [alloc_guest_sa](Registers& r, std::string&) {
        auto** out_ptr = reinterpret_cast<BionicIfaddrs**>(r.x[0]);
        if (!out_ptr) { errno = EINVAL; return net_result(r, -1); }
        *out_ptr = nullptr;
        ifaddrs* host_list = nullptr;
        if (::getifaddrs(&host_list) != 0) return net_result(r, -1);
        BionicIfaddrs* head = nullptr;
        BionicIfaddrs* tail = nullptr;
        for (ifaddrs* cur = host_list; cur; cur = cur->ifa_next) {
            if (!cur->ifa_addr ||
                (cur->ifa_addr->sa_family != AF_INET && cur->ifa_addr->sa_family != AF_INET6)) {
                continue;
            }
            auto* node = static_cast<BionicIfaddrs*>(std::calloc(1, sizeof(BionicIfaddrs)));
            if (!node) break;
            node->ifa_name = cur->ifa_name ? ::strdup(cur->ifa_name) : nullptr;
            uint32_t f = 0;
            if (cur->ifa_flags & IFF_UP) f |= 0x1u;
            if (cur->ifa_flags & IFF_BROADCAST) f |= 0x2u;
            if (cur->ifa_flags & IFF_LOOPBACK) f |= 0x8u;
            if (cur->ifa_flags & IFF_POINTOPOINT) f |= 0x10u;
            if (cur->ifa_flags & IFF_RUNNING) f |= 0x40u;
            if (cur->ifa_flags & IFF_MULTICAST) f |= 0x1000u;
            node->ifa_flags = f;
            node->ifa_addr = alloc_guest_sa(cur->ifa_addr);
            node->ifa_netmask = alloc_guest_sa(cur->ifa_netmask);
            node->ifa_ifu = alloc_guest_sa(cur->ifa_dstaddr);
            if (!head) head = tail = node;
            else { tail->ifa_next = node; tail = node; }
        }
        ::freeifaddrs(host_list);
        *out_ptr = head;
        return net_result(r, 0);
    });
    bind_fn("freeifaddrs", [](Registers& r, std::string&) {
        auto* cur = reinterpret_cast<BionicIfaddrs*>(r.x[0]);
        while (cur) {
            auto* next = cur->ifa_next;
            std::free(cur->ifa_name);
            std::free(cur->ifa_addr);
            std::free(cur->ifa_netmask);
            std::free(cur->ifa_ifu);
            std::free(cur);
            cur = next;
        }
        return true;
    });
}

}  // namespace artlet::guest::a64
