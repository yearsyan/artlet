#include "guest/abi/bionic_dns.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_netdb.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <netdb.h>
#include <string>
#include <vector>

namespace artlet::guest::netdb {
namespace {
using EtherAddress = std::array<unsigned char, 6>;
EtherAddress* parse_ether(const char* text, EtherAddress* out) {
    if (!text || !out) return nullptr;
    EtherAddress result{};
    const char* end = text + std::strlen(text);
    for (size_t i = 0; i < result.size(); ++i) {
        if (i && (text == end || *text++ != ':')) return nullptr;
        auto [next, ec] = std::from_chars(text, end, result[i], 16);
        if (ec != std::errc{}) return nullptr;
        text = next;
    }
    if (text != end) return nullptr;
    *out = result;
    return out;
}

char* format_ether(const EtherAddress* address, char* out) {
    if (!address || !out) return nullptr;
    const auto& a = *address;
    std::snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
    return out;
}

struct HostEntry {
    char* name;
    char** aliases;
    int family, length;
    char** addresses;
};
static_assert(sizeof(HostEntry) == 32 && offsetof(HostEntry, addresses) == 24);
using Address = std::array<unsigned char, 16>;
struct Hosts {
    HostEntry entry{};
    std::string name;
    std::vector<Address> addresses;
    std::vector<char*> list;
    char* aliases[1]{};
    unsigned cursor = 0;

    HostEntry* publish(int family) {
        list.clear();
        for (auto& address : addresses)
            list.push_back(reinterpret_cast<char*>(address.data()));
        list.push_back(nullptr);
        entry = {name.data(), aliases, family, family == 2 ? 4 : 16, list.data()};
        dns::host_error() = 0;
        return &entry;
    }
};
thread_local Hosts hosts;

HostEntry* fail(int code) {
    dns::host_error() = code;
    return nullptr;
}

HostEntry* failed_lookup(int rc) {
    if (rc == EAI_AGAIN) return fail(TRY_AGAIN);
    if (rc == EAI_NONAME) return fail(HOST_NOT_FOUND);
    if (rc == EAI_NODATA) return fail(NO_DATA);
    if (rc == EAI_SYSTEM) {
        dns::set_error(files::linux_error(errno));
        return fail(-1);
    }
    return fail(NO_RECOVERY);
}

HostEntry* by_name(const char* name, int family) {
    if (family != 2 && family != 10) {
        dns::set_error(97);
        return fail(NO_RECOVERY);
    }
    if (!name || !*name) return fail(HOST_NOT_FOUND);
    addrinfo hints{};
    hints.ai_family = family == 2 ? AF_INET : AF_INET6;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    addrinfo* result = nullptr;
    int rc = ::getaddrinfo(name, nullptr, &hints, &result);
    if (rc) return failed_lookup(rc);
    hosts.name = result && result->ai_canonname ? result->ai_canonname : name;
    hosts.addresses.clear();
    for (auto* item = result; item; item = item->ai_next) {
        if (!item->ai_addr || item->ai_family != hints.ai_family) continue;
        Address address{};
        if (family == 2)
            std::memcpy(address.data(), &reinterpret_cast<sockaddr_in*>(item->ai_addr)->sin_addr,
                        4);
        else
            std::memcpy(address.data(), &reinterpret_cast<sockaddr_in6*>(item->ai_addr)->sin6_addr,
                        16);
        if (std::find(hosts.addresses.begin(), hosts.addresses.end(), address) ==
            hosts.addresses.end())
            hosts.addresses.push_back(address);
    }
    if (result) ::freeaddrinfo(result);
    if (hosts.addresses.empty()) return fail(NO_DATA);
    return hosts.publish(family);
}

HostEntry* by_address(const void* addr, uint32_t length, int family) {
    if (!addr || (family != 2 && family != 10) || length != (family == 2 ? 4u : 16u)) {
        dns::set_error(family == 2 || family == 10 ? EINVAL : 97);
        return fail(NO_RECOVERY);
    }
    sockaddr_storage storage{};
    auto* sa = reinterpret_cast<sockaddr*>(&storage);
    socklen_t size = family == 2 ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    sa->sa_family = family == 2 ? AF_INET : AF_INET6;
#ifdef __APPLE__
    sa->sa_len = size;
#endif
    if (family == 2)
        std::memcpy(&reinterpret_cast<sockaddr_in*>(sa)->sin_addr, addr, 4);
    else
        std::memcpy(&reinterpret_cast<sockaddr_in6*>(sa)->sin6_addr, addr, 16);
    char name[NI_MAXHOST]{};
    int rc = ::getnameinfo(sa, size, name, sizeof(name), nullptr, 0, NI_NAMEREQD);
    if (rc) return failed_lookup(rc);
    Address bytes{};
    std::memcpy(bytes.data(), addr, length);
    hosts.addresses.assign(1, bytes);
    hosts.name = name;
    return hosts.publish(family);
}

// The reentrant entry must remain valid after another lookup, including all
// pointer arrays and address bytes. The user buffer need not be aligned.
int pack(
    HostEntry* entry, HostEntry* dest, char* buffer, size_t capacity, HostEntry** out, int* error) {
    if (!out || !error) return EINVAL;
    *out = nullptr;
    *error = dns::host_error();
    if (!entry) return *error == HOST_NOT_FOUND ? 0 : *error;
    if (!buffer || !dest) return EINVAL;
    size_t skip = -uintptr_t(buffer) % alignof(char*);
    size_t count = hosts.addresses.size();
    size_t required =
        skip + (count + 2) * sizeof(char*) + count * entry->length + hosts.name.size() + 1;
    if (capacity < required) {
        *error = -1;  // NETDB_INTERNAL
        dns::set_error(ERANGE);
        return ERANGE;
    }
    auto** pointers = reinterpret_cast<char**>(buffer + skip);
    char* bytes = reinterpret_cast<char*>(pointers + count + 2);
    pointers[0] = nullptr;
    for (size_t i = 0; i < count; ++i) {
        pointers[i + 1] = bytes;
        std::memcpy(bytes, hosts.addresses[i].data(), entry->length);
        bytes += entry->length;
    }
    pointers[count + 1] = nullptr;
    std::memcpy(bytes, hosts.name.c_str(), hosts.name.size() + 1);
    *dest = {bytes, pointers, entry->family, entry->length, pointers + 1};
    *out = dest;
    return 0;
}

struct Service {
    uint16_t port;
    const char* proto;
    const char* name;
    const char* aliases[3]{};
};
constexpr Service services[] = {
#include "guest/abi/android_services.inc"
};

struct ServiceEntry {
    char* name;
    char** aliases;
    int port;
    char* proto;
};
static_assert(sizeof(ServiceEntry) == 32 && offsetof(ServiceEntry, proto) == 24);
thread_local size_t service_cursor = 0;
ServiceEntry* service(const Service& s) {
    thread_local ServiceEntry entry;
    thread_local std::string name, proto, aliases[3];
    thread_local char* list[4];
    name = s.name;
    proto = s.proto;
    for (int i = 0; i < 3; ++i) {
        aliases[i] = s.aliases[i] ? s.aliases[i] : "";
        list[i] = s.aliases[i] ? aliases[i].data() : nullptr;
    }
    list[3] = nullptr;
    entry = {name.data(), list, htons(s.port), proto.data()};
    return &entry;
}
}  // namespace

const char* service_name(int port, const char* proto) {
    for (auto& s : services)
        if (port == htons(s.port) && (!proto || !std::strcmp(proto, s.proto))) return s.name;
    return nullptr;
}

int service_port(const char* name, const char* proto) {
    if (!name) return -1;
    for (auto& s : services) {
        if (proto && std::strcmp(proto, s.proto)) continue;
        if (!std::strcmp(name, s.name)) return s.port;
        for (auto* alias : s.aliases)
            if (alias && !std::strcmp(name, alias)) return s.port;
    }
    return -1;
}

void install_hosts(const dns::Register& add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg("ether_aton_r", &parse_ether);
    reg("ether_ntoa_r", &format_ether);
    reg(
        "ether_aton", +[](const char* text) {
            thread_local EtherAddress address;
            return parse_ether(text, &address);
        });
    reg(
        "ether_ntoa", +[](const EtherAddress* address) {
            thread_local char text[18];
            return format_ether(address, text);
        });
    reg("gethostbyname", +[](const char* name) { return by_name(name, 2); });
    reg("gethostbyname2", &by_name);
    reg("gethostbyaddr", &by_address);
    reg(
        "gethostbyname_r",
        +[](const char* name, HostEntry* dst, char* buf, size_t cap, HostEntry** out, int* err) {
            return pack(by_name(name, 2), dst, buf, cap, out, err);
        });
    reg(
        "gethostbyname2_r",
        +[](const char* name, int af, HostEntry* dst, char* buf, size_t cap, HostEntry** out,
            int* err) { return pack(by_name(name, af), dst, buf, cap, out, err); });
    reg(
        "gethostbyaddr_r", +[](const void* addr, uint32_t size, int af, HostEntry* dst, char* buf,
                               size_t cap, HostEntry** out, int* err) {
            return pack(by_address(addr, size, af), dst, buf, cap, out, err);
        });
    reg("sethostent", +[](int) { hosts.cursor = 0; });
    reg("endhostent", +[] { hosts.cursor = 0; });
    reg(
        "gethostent", +[]() -> HostEntry* {
            if (hosts.cursor >= 2) return nullptr;
            int family = hosts.cursor++ ? 10 : 2;
            Address loop{};
            if (family == 2) loop[0] = 127;
            loop[family == 2 ? 3 : 15] = 1;
            hosts.name = "localhost";
            hosts.addresses.assign(1, loop);
            return hosts.publish(family);
        });
    reg(
        "getservbyname", +[](const char* name, const char* proto) -> ServiceEntry* {
            int port = service_port(name, proto);
            if (port < 0) return nullptr;
            for (auto& s : services)
                if (s.port == port && (!proto || !std::strcmp(proto, s.proto))) return service(s);
            return nullptr;
        });
    reg(
        "getservbyport", +[](int port, const char* proto) -> ServiceEntry* {
            for (auto& s : services)
                if (port == htons(s.port) && (!proto || !std::strcmp(proto, s.proto)))
                    return service(s);
            return nullptr;
        });
    reg("setservent", +[](int) { service_cursor = 0; });
    reg("endservent", +[] { service_cursor = 0; });
    reg(
        "getservent", +[]() -> ServiceEntry* {
            return service_cursor < std::size(services) ? service(services[service_cursor++])
                                                        : nullptr;
        });
    // Android's bionic/netdb.cpp exposes empty networks and protocols
    // databases. Never enumerate the host's private networks or services.
    reg("getnetbyname", +[](const char*) -> void* { return nullptr; });
    reg("getnetbyaddr", +[](uint32_t, int) -> void* { return nullptr; });
    reg("getnetent", +[]() -> void* { return nullptr; });
    reg("setnetent", +[](int) {});
    reg("endnetent", +[] {});
    reg("getprotobyname", +[](const char*) -> void* { return nullptr; });
    reg("getprotobynumber", +[](int) -> void* { return nullptr; });
    reg("getprotoent", +[]() -> void* { return nullptr; });
    reg("setprotoent", +[](int) {});
    reg("endprotoent", +[] {});
}
}  // namespace artlet::guest::netdb
