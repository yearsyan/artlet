#pragma once

#include <string_view>

namespace artlet::vfs::policy {
inline constexpr auto domain = "u:r:untrusted_app:s0";
inline constexpr std::string_view restricted_net_tables[] = {
    "arp", "dev", "if_inet6", "netlink", "route", "tcp", "tcp6", "udp", "udp6", "unix", "wireless",
};
std::string_view label(std::string_view path);
bool allows(std::string_view subject,
            std::string_view target,
            std::string_view cls,
            std::string_view permission);
}  // namespace artlet::vfs::policy
