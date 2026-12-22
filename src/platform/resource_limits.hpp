#pragma once
#include <cstdint>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>

namespace artlet::resource_limits {
// Both Bionic LP64 targets use Linux resource numbers and UINT64_MAX infinity.
struct Limit {
    uint64_t soft, hard;
};
static_assert(sizeof(Limit) == 16);

// Returns a Linux syscall result. A null input or output disables that direction.
long update(int pid, int key, const Limit* next, Limit* prior);
std::string describe();
void reset();
uint64_t open_max();
int minimum_nice();
bool can_open();
int accept_fd(int fd);
int duplicate(int fd);
int duplicate_to(int fd, int target);
int control(int fd, int cmd, long arg);
int make_pipe(int* out);
int make_pipe2(int* out, int flags);
int make_socket(int domain, int type, int protocol);
int socket_pair(int domain, int type, int protocol, int* out);
int accept_connection(int listener, sockaddr* address, socklen_t* size);
#ifdef __linux__
int accept_flags(int listener, sockaddr* address, socklen_t* size, int flags);
#endif
uint64_t splice_room(int fd, const off_t* offset);
ssize_t write(int fd, const void* data, size_t length);
ssize_t pwrite(int fd, const void* data, size_t length, off_t offset);
ssize_t writev(int fd, const iovec* data, int count);
int truncate_fd(int fd, off_t length);
}  // namespace artlet::resource_limits
