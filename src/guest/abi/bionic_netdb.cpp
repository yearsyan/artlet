#include "guest/abi/bionic_netdb.hpp"
#include "runtime/host_network.hpp"
#include "guest/abi/bionic_accounts.hpp"
#include "guest/abi/bionic_dns.hpp"
#include "guest/abi/bionic_files.hpp"
#include <string>

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace artlet::guest {

namespace {

// Verified exact Bionic LP64 x86_64 struct addrinfo layout (swaps ai_canonname & ai_addr vs glibc!).
struct BionicAddrInfo {
    int32_t ai_flags;
    int32_t ai_family;
    int32_t ai_socktype;
    int32_t ai_protocol;
    socklen_t ai_addrlen;
    int32_t _pad;
    char* ai_canonname;        // offset 24 in Bionic (32 in glibc)
    struct sockaddr* ai_addr;  // offset 32 in Bionic (24 in glibc)
    BionicAddrInfo* ai_next;   // offset 40 in both
};

static_assert(sizeof(BionicAddrInfo) == 48);
static_assert(offsetof(BionicAddrInfo, ai_canonname) == 24);
static_assert(offsetof(BionicAddrInfo, ai_addr) == 32);
static_assert(offsetof(BionicAddrInfo, ai_next) == 40);

// Verified Bionic <netdb.h> AI_* / NI_* / EAI_* constants (NDK r28b).
constexpr int kBionicAiPassive = 0x0001;
constexpr int kBionicAiCanonname = 0x0002;
constexpr int kBionicAiNumericHost = 0x0004;
constexpr int kBionicAiNumericServ = 0x0008;
constexpr int kBionicAiAll = 0x0100;
constexpr int kBionicAiAddrConfig = 0x0400;
constexpr int kBionicAiV4Mapped = 0x0800;

constexpr int kBionicNiNoFqdn = 1;
constexpr int kBionicNiNumericHost = 2;
constexpr int kBionicNiNameReqd = 4;
constexpr int kBionicNiNumericServ = 8;
constexpr int kBionicNiDgram = 16;

constexpr int kBionicEaiAddrFamily = 1;
constexpr int kBionicEaiAgain = 2;
constexpr int kBionicEaiBadFlags = 3;
constexpr int kBionicEaiFail = 4;
constexpr int kBionicEaiFamily = 5;
constexpr int kBionicEaiMemory = 6;
constexpr int kBionicEaiNoData = 7;
constexpr int kBionicEaiNoName = 8;
constexpr int kBionicEaiService = 9;
constexpr int kBionicEaiSocktype = 10;
constexpr int kBionicEaiSystem = 11;
constexpr int kBionicEaiBadHints = 12;
constexpr int kBionicEaiProtocol = 13;
constexpr int kBionicEaiOverflow = 14;

int translate_bionic_ai_flags_to_host(int bf) {
    int hf = 0;
    if (bf & kBionicAiPassive) hf |= AI_PASSIVE;
    if (bf & kBionicAiCanonname) hf |= AI_CANONNAME;
    if (bf & kBionicAiNumericHost) hf |= AI_NUMERICHOST;
    if (bf & kBionicAiNumericServ) hf |= AI_NUMERICSERV;
    if (bf & kBionicAiAll) hf |= AI_ALL;
    if (bf & kBionicAiAddrConfig) hf |= AI_ADDRCONFIG;
    if (bf & kBionicAiV4Mapped) hf |= AI_V4MAPPED;
    return hf;
}

int translate_host_ai_flags_to_bionic(int hf) {
    int bf = 0;
    if (hf & AI_PASSIVE) bf |= kBionicAiPassive;
    if (hf & AI_CANONNAME) bf |= kBionicAiCanonname;
    if (hf & AI_NUMERICHOST) bf |= kBionicAiNumericHost;
    if (hf & AI_NUMERICSERV) bf |= kBionicAiNumericServ;
    if (hf & AI_ALL) bf |= kBionicAiAll;
    if (hf & AI_ADDRCONFIG) bf |= kBionicAiAddrConfig;
    if (hf & AI_V4MAPPED) bf |= kBionicAiV4Mapped;
    return bf;
}

int translate_bionic_ni_flags_to_host(int bf) {
    int hf = 0;
    if (bf & kBionicNiNoFqdn) hf |= NI_NOFQDN;
    if (bf & kBionicNiNumericHost) hf |= NI_NUMERICHOST;
    if (bf & kBionicNiNameReqd) hf |= NI_NAMEREQD;
    if (bf & kBionicNiNumericServ) hf |= NI_NUMERICSERV;
    if (bf & kBionicNiDgram) hf |= NI_DGRAM;
    return hf;
}

int translate_host_eai_to_bionic(int he) {
    switch (he) {
        case 0: return 0;
        case EAI_ADDRFAMILY: return kBionicEaiAddrFamily;
        case EAI_AGAIN: return kBionicEaiAgain;
        case EAI_BADFLAGS: return kBionicEaiBadFlags;
        case EAI_FAIL: return kBionicEaiFail;
        case EAI_FAMILY: return kBionicEaiFamily;
        case EAI_MEMORY: return kBionicEaiMemory;
        case EAI_NODATA: return kBionicEaiNoData;
        case EAI_NONAME: return kBionicEaiNoName;
        case EAI_SERVICE: return kBionicEaiService;
        case EAI_SOCKTYPE: return kBionicEaiSocktype;
        case EAI_SYSTEM: return kBionicEaiSystem;
        case EAI_OVERFLOW: return kBionicEaiOverflow;
        default: return kBionicEaiFail;
    }
}

int translate_bionic_eai_to_host(int be) {
    switch (be) {
        case 0: return 0;
        case kBionicEaiAddrFamily: return EAI_ADDRFAMILY;
        case kBionicEaiAgain: return EAI_AGAIN;
        case kBionicEaiBadFlags: return EAI_BADFLAGS;
        case kBionicEaiFail: return EAI_FAIL;
        case kBionicEaiFamily: return EAI_FAMILY;
        case kBionicEaiMemory: return EAI_MEMORY;
        case kBionicEaiNoData: return EAI_NODATA;
        case kBionicEaiNoName: return EAI_NONAME;
        case kBionicEaiService: return EAI_SERVICE;
        case kBionicEaiSocktype: return EAI_SOCKTYPE;
        case kBionicEaiSystem: return EAI_SYSTEM;
        case kBionicEaiOverflow: return EAI_OVERFLOW;
        default: return EAI_FAIL;
    }
}

extern "C" void bionic_freeaddrinfo(BionicAddrInfo* res) {
    while (res) {
        BionicAddrInfo* next = res->ai_next;
        std::free(res->ai_canonname);
        std::free(res->ai_addr);
        std::free(res);
        res = next;
    }
}

extern "C" int bionic_getaddrinfo(const char* node,
                                  const char* service,
                                  const BionicAddrInfo* b_hints,
                                  BionicAddrInfo** b_res) {
    if (!b_res) return kBionicEaiFail;
    *b_res = nullptr;
    if (!node && !service) return kBionicEaiNoName;

    // Always pass an explicit zero-initialized hints struct to glibc when b_hints == nullptr
    // so Bionic's zero default flags are preserved (avoiding glibc's AI_V4MAPPED|AI_ADDRCONFIG).
    struct addrinfo h_hints{};
    if (b_hints) {
        if (b_hints->ai_addrlen || b_hints->ai_canonname || b_hints->ai_addr || b_hints->ai_next)
            return kBionicEaiBadHints;
        constexpr int allowed = kBionicAiPassive | kBionicAiCanonname | kBionicAiNumericHost |
                                kBionicAiNumericServ | kBionicAiAddrConfig;
        if (b_hints->ai_flags & ~allowed) return kBionicEaiBadFlags;
        if (b_hints->ai_family != 0 && b_hints->ai_family != 2 && b_hints->ai_family != 10)
            return kBionicEaiFamily;
        h_hints.ai_flags = translate_bionic_ai_flags_to_host(b_hints->ai_flags);
        h_hints.ai_family = b_hints->ai_family == 10 ? AF_INET6 : b_hints->ai_family;
        h_hints.ai_socktype = b_hints->ai_socktype;
        h_hints.ai_protocol = b_hints->ai_protocol;
        if (h_hints.ai_protocol &&
            ((h_hints.ai_socktype == SOCK_STREAM && h_hints.ai_protocol != IPPROTO_TCP) ||
             (h_hints.ai_socktype == SOCK_DGRAM && h_hints.ai_protocol != IPPROTO_UDP)))
            return kBionicEaiBadHints;
    }

    std::string port;
    if (service) {
        if (h_hints.ai_socktype == SOCK_RAW) return kBionicEaiService;
        const auto* end = service + std::strlen(service);
        uint16_t numeric;
        auto parsed = std::from_chars(service, end, numeric);
        if (parsed.ptr == end && parsed.ec == std::errc::result_out_of_range)
            return kBionicEaiService;  // glibc would silently wrap to a 16-bit port.
        if (parsed.ptr != end || parsed.ec != std::errc{}) {
            if (h_hints.ai_flags & AI_NUMERICSERV) return kBionicEaiNoName;
            const bool udp = h_hints.ai_socktype == SOCK_DGRAM || h_hints.ai_protocol == IPPROTO_UDP;
            const bool tcp = h_hints.ai_socktype == SOCK_STREAM || h_hints.ai_protocol == IPPROTO_TCP;
            int number = netdb::service_port(service, udp ? "udp" : tcp ? "tcp" : nullptr);
            if (number < 0) return kBionicEaiService;
            port = std::to_string(number);
            service = port.c_str();
        }
    }
    struct addrinfo* h_res = nullptr;
    int rc = ::getaddrinfo(node, service, &h_hints, &h_res);
    if (rc != 0) {
        if (rc == EAI_SYSTEM) dns::set_error(files::linux_error(errno));
        return translate_host_eai_to_bionic(rc);
    }

    BionicAddrInfo* head = nullptr;
    BionicAddrInfo** tail = &head;
    for (struct addrinfo* cur = h_res; cur != nullptr; cur = cur->ai_next) {
        auto* dst = static_cast<BionicAddrInfo*>(std::calloc(1, sizeof(BionicAddrInfo)));
        if (!dst) {
            ::freeaddrinfo(h_res);
            bionic_freeaddrinfo(head);
            return kBionicEaiMemory;
        }
        dst->ai_flags = translate_host_ai_flags_to_bionic(cur->ai_flags);
        dst->ai_family = cur->ai_family == AF_INET6 ? 10 : cur->ai_family;
        dst->ai_socktype = cur->ai_socktype;
        dst->ai_protocol = cur->ai_protocol;
        dst->ai_addrlen = cur->ai_addrlen;
        if (cur->ai_canonname) {
            dst->ai_canonname = ::strdup(cur->ai_canonname);
            if (!dst->ai_canonname) {
                std::free(dst);
                ::freeaddrinfo(h_res);
                bionic_freeaddrinfo(head);
                return kBionicEaiMemory;
            }
        }
        if (cur->ai_addr && cur->ai_addrlen > 0) {
            dst->ai_addr = static_cast<struct sockaddr*>(std::malloc(cur->ai_addrlen));
            if (!dst->ai_addr) {
                std::free(dst->ai_canonname);
                std::free(dst);
                ::freeaddrinfo(h_res);
                bionic_freeaddrinfo(head);
                return kBionicEaiMemory;
            }
            std::memcpy(dst->ai_addr, cur->ai_addr, cur->ai_addrlen);
            // Darwin stores sa_len and sa_family in separate bytes.
            const uint16_t family = dst->ai_family;
            std::memcpy(dst->ai_addr, &family, sizeof(family));
        }
        *tail = dst;
        tail = &dst->ai_next;
    }
    ::freeaddrinfo(h_res);
    *b_res = head;
    return 0;
}

extern "C" const char* bionic_gai_strerror(int bionic_errcode) {
    if (bionic_errcode == kBionicEaiBadHints) return "Invalid value for hints";
    if (bionic_errcode == kBionicEaiProtocol) return "Resolved protocol is unknown";
    return ::gai_strerror(translate_bionic_eai_to_host(bionic_errcode));
}

extern "C" int bionic_getnameinfo(const struct sockaddr* sa,
                                  socklen_t salen,
                                  char* host,
                                  size_t hostlen,
                                  char* serv,
                                  size_t servlen,
                                  int b_flags) {
    if (hostlen > std::numeric_limits<socklen_t>::max() ||
        servlen > std::numeric_limits<socklen_t>::max()) {
        return kBionicEaiOverflow;
    }
    if (!sa || salen < 2) return kBionicEaiFamily;
    uint16_t family;
    std::memcpy(&family, sa, sizeof(family));
    if (family != 2 && family != 10) return kBionicEaiFamily;
    socklen_t size = family == 2 ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (salen < size) return kBionicEaiFamily;
    sockaddr_storage storage{};
    std::memcpy(&storage, sa, size);
    auto* local = reinterpret_cast<sockaddr*>(&storage);
    local->sa_family = family == 2 ? AF_INET : AF_INET6;
#ifdef __APPLE__
    local->sa_len = size;
#endif
    int h_flags = translate_bionic_ni_flags_to_host(b_flags);
    int rc = ::getnameinfo(local, size, host, static_cast<socklen_t>(hostlen), serv,
                           static_cast<socklen_t>(servlen), h_flags | NI_NUMERICSERV);
    if (rc == EAI_SYSTEM) dns::set_error(files::linux_error(errno));
    if (!rc && serv && servlen && !(h_flags & NI_NUMERICSERV)) {
        uint16_t port;
        std::memcpy(&port, reinterpret_cast<const char*>(sa) + 2, sizeof(port));
        auto name = netdb::service_name(port, h_flags & NI_DGRAM ? "udp" : "tcp");
        if (name) {
            if (std::strlen(name) >= servlen) return kBionicEaiOverflow;
            std::strcpy(serv, name);
        }
    }
    return translate_host_eai_to_bionic(rc);
}

#ifndef __APPLE__
// Protect Host ART's environment variables (ANDROID_ROOT, ANDROID_DATA, etc.) from Guest clearenv.
extern "C" int bionic_clearenv() {
    return 0;
}

// Unprivileged Android app identity cannot mutate Host Linux credentials.
extern "C" int bionic_set_cred_eperm() {
    errno = EPERM;
    return -1;
}

#endif
}  // namespace

// Host adaptation of frameworks/base/native/android/net.c. Keep guest
// addrinfo allocation, errno and the DNS worker descriptors on their own ABI.
void register_ndk_network_symbols(const dns::Register& add) {
    namespace net = artlet::connectivity;
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(+fn)); };
    reg("android_getaddrinfofornetwork", [](uint64_t n, const char* host, const char* service,
                                           const BionicAddrInfo* hints, BionicAddrInfo** out) {
        if (int err = net::check(n, true)) {
            if (out) *out = nullptr;
            dns::set_error(-err);
            return kBionicEaiSystem;
        }
        return bionic_getaddrinfo(host, service, hints, out);
    });
    reg("android_getprocnetwork", [](uint64_t* out) {
        if (!out) { dns::set_error(EINVAL); return -1; }
        *out = net::bound(false);
        return 0;
    });
    reg("android_getprocdns", [](uint64_t* out) {
        if (!out) { dns::set_error(EINVAL); return -1; }
        *out = net::bound(true);
        return 0;
    });
    reg("android_setprocnetwork", [](uint64_t n) {
        if (int err = net::bind(n, false)) { dns::set_error(-err); return -1; }
        return 0;
    });
    reg("android_setprocdns", [](uint64_t n) {
        if (int err = net::bind(n, true)) { dns::set_error(-err); return -1; }
        return 0;
    });
    reg("android_setsocknetwork", [](uint64_t n, int fd) {
        if (int err = net::socket_network(n, fd)) { dns::set_error(-err); return -1; }
        return 0;
    });
    reg("android_res_nquery", net::query);
    reg("android_res_nsend", net::send_query);
    reg("android_res_nresult", net::result);
    reg("android_res_cancel", net::cancel);
    reg("android_tag_socket", [](int fd, uint32_t tag) {
        return net::tag_socket(fd, tag, UINT32_MAX, false);
    });
    reg("android_tag_socket_with_uid", [](int fd, uint32_t tag, uint32_t uid) {
        if (uid != UINT32_MAX && uid != process::app_uid()) return -EPERM;
        return net::tag_socket(fd, tag, uid, false);
    });
    reg("android_untag_socket", [](int fd) { return net::tag_socket(fd, 0, 0, true); });
}

void register_bionic_netdb(const dns::Register& add, bool arm64) {
    auto reg = [&](const char* name, auto ptr) { add(name, reinterpret_cast<void*>(ptr)); };
    reg("getaddrinfo", &bionic_getaddrinfo);
    reg("freeaddrinfo", &bionic_freeaddrinfo);
    reg("gai_strerror", &bionic_gai_strerror);
    reg("getnameinfo", &bionic_getnameinfo);
    netdb::install_hosts(add);
    dns::install(add, arm64);
}

#ifndef __APPLE__
void register_bionic_netdb_and_cred_symbols(const dns::Register& add, bool arm64) {
    register_bionic_netdb(add, arm64);
    auto reg = [&](const char* name, auto ptr) { add(name, reinterpret_cast<void*>(ptr)); };
    reg("clearenv", &bionic_clearenv);
    reg("setuid", &bionic_set_cred_eperm);
    reg("seteuid", &bionic_set_cred_eperm);
    reg("setgid", &bionic_set_cred_eperm);
    reg("setegid", &bionic_set_cred_eperm);
    reg("setreuid", &bionic_set_cred_eperm);
    reg("setregid", &bionic_set_cred_eperm);
    reg("setresuid", &bionic_set_cred_eperm);
    reg("setresgid", &bionic_set_cred_eperm);
    reg("setgroups", &bionic_set_cred_eperm);
}

#endif
}  // namespace artlet::guest
