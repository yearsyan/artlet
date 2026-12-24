#pragma once
#include "guest/rewriter/imports.hpp"

#include <optional>
#include <time.h>

namespace artlet::guest::a64 {
int darwin_to_linux_errno(int e);
// Android and Darwin assign different numeric IDs to the same clocks.
// Resolution queries and timestamps must agree on the clock's availability.
inline std::optional<clockid_t> host_clock(int guest_id) {
    switch (guest_id) {
        case 0: case 5: return CLOCK_REALTIME;
        case 1: case 4: case 6: case 7: return CLOCK_MONOTONIC;
        case 2: return CLOCK_PROCESS_CPUTIME_ID;
        case 3: return CLOCK_THREAD_CPUTIME_ID;
        default: return std::nullopt;
    }
}
void set_rewriter_logical_uid(uint32_t uid);
uint32_t rewriter_logical_uid();
void install_platform(Rewriter& engine, Imports& imports);
void install_android_imports(Rewriter& engine, Imports& imports);
void install_threads(Rewriter& engine, Imports& imports);
void set_io_root(const std::string& lib64);
std::optional<int64_t> io_syscall(uint64_t number, const uint64_t* args);
std::optional<int64_t> net_syscall(uint64_t number, const uint64_t* args);
void update_local_socket_alias(int source, int target);
int64_t vm_syscall(Rewriter& engine, uint64_t number, const uint64_t* args);
void install_io(Rewriter& engine, Imports& imports);
void install_net(Rewriter& engine, Imports& imports);
uintptr_t resolve_graphics(Rewriter& engine, const char* name);
}  // namespace artlet::guest::a64
