#pragma once

#include <functional>

namespace artlet::guest {

namespace netdb {
int service_port(const char* name, const char* proto);
const char* service_name(int port, const char* proto);
void install_hosts(const std::function<void(const char*, void*)>& add);
}  // namespace netdb

void register_bionic_netdb(const std::function<void(const char*, void*)>& add, bool arm64);
#ifndef __APPLE__
void register_bionic_netdb_and_cred_symbols(const std::function<void(const char*, void*)>& add,
                                            bool arm64 = false);
#endif

}  // namespace artlet::guest
