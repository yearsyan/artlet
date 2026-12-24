#pragma once

#include <poll.h>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/uio.h>

namespace artlet::vfs {
struct Node;
}
namespace artlet::session {
// The guest uses the runtime PID for thread and signal routing. It sees
// one synthetic parent and no other host processes.
struct State {
    int parent = 1, group = 1, sid = 1, tty = 0, foreground = -1;
};
State snapshot();
void reset();
int get_group(int pid);
int get_session(int pid);
int set_group(int pid, int group);
int create_session();

bool managed(std::string_view path);
int device_number(std::string_view path);
int node(std::string_view path, vfs::Node& out);
int open_device(std::string_view path, int flags);
std::string terminal_name(int fd);
int master_id(int fd);
int control(int fd, unsigned request, void* arg);
bool control_request(unsigned request);
int login(int fd);
int descriptor(int fd);
int close_fd(int fd);
int replace_standard(int fd, int target);
int poll(pollfd* fds, nfds_t count, int timeout);
// Ask the kernel to validate guest buffers without changing page permissions.
bool copy_from_guest(void* out, const void* in, size_t bytes);
bool copy_to_guest(void* out, const void* in, size_t bytes);
ssize_t read_selfv(pid_t pid, const iovec* local, size_t local_count, const iovec* remote,
                   size_t remote_count, unsigned long flags);
ssize_t readv(int fd, const iovec* data, int count);
ssize_t read(int fd, void* out, size_t size);
ssize_t write(int fd, const void* in, size_t size);
}  // namespace artlet::session
