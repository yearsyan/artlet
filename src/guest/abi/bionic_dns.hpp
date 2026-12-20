#pragma once
#include <functional>

namespace artlet::guest::dns {
using Register = std::function<void(const char*, void*)>;
// h_errno is a guest TLS slot, independent of libc's internal resolver state.
int& host_error();
void set_error(int linux_errno);
void install(const Register& add, bool arm64);
void install_resolver(const Register& add);
void install_tables(const Register& data);
}  // namespace artlet::guest::dns
