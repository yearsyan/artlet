#pragma once
#include "guest/rewriter/imports.hpp"

#include <optional>

namespace artlet::guest::a64 {
int darwin_to_linux_errno(int e);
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
