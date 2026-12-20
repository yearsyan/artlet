#pragma once

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <string>
#include <sys/socket.h>

namespace wire {
// A private socketpair. Big endian length, opcode, payload. Pixels are BGRA.
constexpr int kChildFd = 3;
constexpr size_t kMaxPacket = 64 * 1024 * 1024;

// The app owns one private control socket. Each new WebView sends its
// own socket endpoint, so a large frame cannot block another view's replies.
inline int endpoint(int control, int descriptor = -1) {
    const bool sending = descriptor >= 0;
    char tag = 'V';
    iovec vec{&tag, 1};
    alignas(cmsghdr) char ancillary[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov = &vec;
    msg.msg_iovlen = 1;
    msg.msg_control = ancillary;
    msg.msg_controllen = sizeof(ancillary);
    if (sending) {
        auto* h = CMSG_FIRSTHDR(&msg);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(h), &descriptor, sizeof(descriptor));
    }
    ssize_t result;
    do {
        result = sending ? sendmsg(control, &msg, MSG_NOSIGNAL) : recvmsg(control, &msg, 0);
    } while (result < 0 && errno == EINTR);
    if (result != 1 || tag != 'V') return -1;
    if (!sending) {
        auto* h = CMSG_FIRSTHDR(&msg);
        if (!h || h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS
                || h->cmsg_len != CMSG_LEN(sizeof(int))) return -1;
        std::memcpy(&descriptor, CMSG_DATA(h), sizeof(descriptor));
        fcntl(descriptor, F_SETFD, FD_CLOEXEC);
    }
    return descriptor;
}

inline bool transfer(int fd, char* data, size_t size, bool writing) {
    while (size) {
        ssize_t n = writing ? send(fd, data, size, MSG_NOSIGNAL) : recv(fd, data, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= n;
    }
    return true;
}

inline bool read(int fd, std::string& message) {
    uint32_t length;
    if (!transfer(fd, reinterpret_cast<char*>(&length), sizeof(length), false)) return false;
    length = ntohl(length);
    if (!length || length > kMaxPacket) return false;
    message.resize(length);
    return transfer(fd, message.data(), length, false);
}

inline bool write(int fd, std::string& message) {
    if (message.empty() || message.size() > kMaxPacket) return false;
    uint32_t length = htonl(message.size());
    return transfer(fd, reinterpret_cast<char*>(&length), sizeof(length), true)
            && transfer(fd, message.data(), message.size(), true);
}

inline void append(std::string& message, int value) {
    uint32_t word = htonl(value);
    message.append(reinterpret_cast<char*>(&word), sizeof(word));
}

inline int number(const std::string& message, size_t offset) {
    if (offset + 4 > message.size()) return 0;
    uint32_t word;
    std::memcpy(&word, message.data() + offset, sizeof(word));
    return static_cast<int32_t>(ntohl(word));
}
}  // namespace wire
