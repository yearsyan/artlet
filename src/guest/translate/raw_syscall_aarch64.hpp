#pragma once

#include "guest/abi/arm64_stat.hpp"

#include <cstddef>
#include <cstdint>

namespace artlet::guest::translate {

class GuestThreadContext;

using ::artlet::guest::AArch64Stat;

void host_stat_to_aarch64(const struct stat& src, AArch64Stat* dst);

// Exact Linux AArch64 struct epoll_event layout (16 bytes, data naturally aligned at offset 8).
// Linux x86_64 uses __attribute__((__packed__)) (12 bytes, data at offset 4).
struct AArch64EpollEvent {
    uint32_t events;
    uint32_t pad;
    uint64_t data;
};

static_assert(sizeof(AArch64EpollEvent) == 16);
static_assert(offsetof(AArch64EpollEvent, data) == 8);

int aarch64_epoll_ctl(int epfd, int op, int fd, const AArch64EpollEvent* event);
int aarch64_epoll_wait(int epfd, AArch64EpollEvent* events, int maxevents, int timeout,
                       const uint64_t* sigmask = nullptr);

// Translates architecture-dependent Linux O_* open/fcntl flags between AArch64 and x86_64
// (O_DIRECTORY, O_NOFOLLOW, O_DIRECT, O_LARGEFILE, and composite O_TMPFILE).
int aarch64_open_flags_to_host(int guest_flags);
int host_open_flags_to_aarch64(int host_flags);

// Apply the Bionic mask to this thread's translated signal queue. Leave the
// ART and glibc handler masks alone. Returns zero or a positive errno code.
int aarch64_apply_sigprocmask(int how, const uint64_t* guest_set, uint64_t* guest_oldset);

// Handles a genuine AArch64 Linux SVC #0 syscall (number in x8, args in x0..x5, result in x0).
// Preserves host errno (raw kernel SVC returns -errno in x0 without mutating user errno).
// Always runs OUTSIDE Dynarmic::A64::Jit::Run().
void handle_aarch64_raw_syscall(GuestThreadContext& ctx);

}  // namespace artlet::guest::translate
