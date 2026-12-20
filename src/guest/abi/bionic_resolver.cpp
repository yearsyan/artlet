#include "guest/abi/bionic_dns.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_libc_ext.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <resolv.h>
#include <unordered_map>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#ifdef __linux__
extern "C" {
extern const struct res_sym __p_class_syms[];
extern const struct res_sym __p_type_syms[];
}
#endif
namespace artlet::guest::dns {
namespace {
// Android's LP64 resolv_private.h uses a leading netid and four IPv4
// slots. Host extensions, IPv6 configuration and sockets stay private.
struct Address {
    uint16_t family, port;
    in_addr ip;
    uint8_t padding[8];
    sockaddr_in native() const {
        sockaddr_in out{};
#ifdef __APPLE__
        out.sin_len = sizeof out;
#endif
        out.sin_family = family;
        out.sin_port = port;
        out.sin_addr = ip;
        return out;
    }
};
struct State {
    uint32_t netid;
    int retrans, retry;
    unsigned long options;
    int count;
    Address servers[4];
    uint16_t id;
    char* search[7];
    char domain[256];
    unsigned long print_flags;
    uint8_t ndots, unused[3];
    uint32_t sort_list[10][2];
    uintptr_t hooks[2];
    int error;
};
static_assert(sizeof(Address) == 16 && offsetof(State, servers) == 28 &&
              offsetof(State, id) == 92 && offsetof(State, search) == 96 &&
              offsetof(State, error) == 520);

// Only common BIND option bits are portable. Keep the host resolver's
// private flags intact, notably its IPv6 and platform-specific defaults.
constexpr unsigned long options = RES_INIT | RES_DEBUG | RES_USEVC | RES_IGNTC | RES_RECURSE |
                                  RES_DEFNAMES | RES_STAYOPEN | RES_DNSRCH | RES_ROTATE;
constexpr unsigned long android_edns = 0x40000000;
struct Resolver {
    std::mutex lock;
    struct __res_state native {};
    bool initialized = false;
    Address servers[4]{};
    int count = 0;
    ~Resolver() {
        if (!initialized) return;
#ifdef __APPLE__
        res_ndestroy(&native);
#else
        res_nclose(&native);
#endif
    }

    void publish(State& state) {
        state = {};
        state.retrans = native.retrans;
        state.retry = native.retry;
        state.options =
            (native.options & options) | ((native.options & RES_USE_EDNS0) ? android_edns : 0);
        state.id = native.id;
        state.ndots = native.ndots;
        size_t used = 0;
        for (int i = 0; i < 6 && native.dnsrch[i]; ++i) {
            size_t len = std::strlen(native.dnsrch[i]) + 1;
            if (len > sizeof(state.domain) - used) break;
            state.search[i] = state.domain + used;
            std::memcpy(state.search[i], native.dnsrch[i], len);
            used += len;
        }
        for (int i = 0; i < std::min(native.nscount, MAXNS); ++i) {
            const auto& a = native.nsaddr_list[i];
            if (a.sin_family == AF_INET) servers[count++] = {AF_INET, a.sin_port, a.sin_addr, {}};
        }
        state.count = count;
        std::memcpy(state.servers, servers, sizeof servers);
    }

    int configure(const State& state) {
        if (state.count < 0 || state.count > MAXNS) return EINVAL;
        if (count != state.count || std::memcmp(servers, state.servers, count * sizeof(Address))) {
            if (!state.count) return EINVAL;
            for (int i = 0; i < state.count; ++i)
                if (state.servers[i].family != AF_INET) return EINVAL;
#ifdef __APPLE__
            union res_sockaddr_union addresses[MAXNS]{};
            for (int i = 0; i < state.count; ++i)
                addresses[i].sin = state.servers[i].native();
            res_setservers(&native, addresses, state.count);
#else
            // Drop cached addresses/sockets when a caller replaces the server.
            res_nclose(&native);
            native._u._ext.nscount = 0;
            native.nscount = state.count;
            for (int i = 0; i < state.count; ++i)
                native.nsaddr_list[i] = state.servers[i].native();
#endif
            count = state.count;
            std::memcpy(servers, state.servers, sizeof servers);
        }
        native.retrans = std::clamp(state.retrans, 1, 30);
        native.retry = std::clamp(state.retry, 1, 5);
        native.options = (native.options & ~(options | RES_USE_EDNS0)) | (state.options & options) |
                         RES_INIT | ((state.options & android_edns) ? RES_USE_EDNS0 : 0);
        native.id = state.id;
        native.ndots = state.ndots & 15;
        for (int i = 0; i < 6; ++i)
            native.dnsrch[i] = state.search[i];
        native.dnsrch[6] = nullptr;
        return 0;
    }
};

std::mutex registry_lock;
std::unordered_map<State*, std::shared_ptr<Resolver>> registry;

int invalid(int error = EINVAL) {
    host_error() = NO_RECOVERY;
    set_error(files::linux_error(error));
    return -1;
}
int initialize(State* state) {
    if (!state) return invalid();
    auto ctx = std::make_shared<Resolver>();
    if (res_ninit(&ctx->native) < 0) return invalid(errno ? errno : EIO);
    ctx->initialized = true;
    std::lock_guard lock(registry_lock);
    ctx->publish(*state);
    registry[state] = std::move(ctx);
    host_error() = 0;
    return 0;
}
void close_state(State* state) {
    std::lock_guard lock(registry_lock);
    registry.erase(state);
}

template <class Fn>
int query(State* state, Fn fn) {
    std::shared_ptr<Resolver> ctx;
    {
        std::lock_guard lock(registry_lock);
        auto it = registry.find(state);
        if (it == registry.end()) return invalid();
        ctx = it->second;
    }
    std::lock_guard lock(ctx->lock);
    int saved = errno, previous = h_errno;
    if (auto error = ctx->configure(*state)) return invalid(error);
    errno = h_errno = ctx->native.res_h_errno = 0;
    int result = fn(&ctx->native);
    int error = errno;
    int reason = ctx->native.res_h_errno ? ctx->native.res_h_errno : h_errno;
    state->error = host_error() = result < 0 ? (reason ? reason : NO_RECOVERY) : 0;
    state->id = ctx->native.id;
    h_errno = previous;
    errno = saved;
    if (result < 0 && error) set_error(files::linux_error(error));
    return result;
}
using Byte = unsigned char;
int make_query(State* state,
               int op,
               const char* name,
               int cls,
               int type,
               const Byte* data,
               int len,
               const Byte* extra,
               Byte* out,
               int size) {
    if (!name || !out || size < 0 || len < 0) return invalid();
    return query(state, [&](res_state s) {
        return res_nmkquery(s, op, name, cls, type, data, len, extra, out, size);
    });
}
int send_query(State* state, const Byte* packet, int len, Byte* out, int size) {
    if (!packet || len < 12 || !out || size < 12) return invalid();
    return query(state, [&](res_state s) { return res_nsend(s, packet, len, out, size); });
}
template <bool Search>
int lookup(State* state, const char* name, int cls, int type, Byte* out, int size) {
    if (!name || !out || size < 12) return invalid();
    return query(state, [&](res_state s) {
        return Search ? res_nsearch(s, name, cls, type, out, size)
                      : res_nquery(s, name, cls, type, out, size);
    });
}
int domain_query(
    State* state, const char* name, const char* domain, int cls, int type, Byte* out, int size) {
    if (!name || !out || size < 12) return invalid();
    return query(state, [&](res_state s) {
        return res_nquerydomain(s, name, domain, cls, type, out, size);
    });
}
int is_server(const Address* addr) {
    if (!addr || addr->family != AF_INET) return 0;
    auto native = addr->native();
    return res_isourserver(&native);
}
char* date(unsigned long seconds) {
    thread_local char out[15];
    time_t t = seconds;
    tm utc{};
    if (!gmtime_r(&t, &utc) || !strftime(out, sizeof out, "%Y%m%d%H%M%S", &utc)) return nullptr;
    return out;
}
const char* format_loc(const Byte* record, char* ascii, size_t size) {
    // Bionic adds a size argument to the traditional BSD function.
    thread_local char text[512];
    if (!record || !loc_ntoa(record, text)) return nullptr;
    if (!ascii) return text;
    if (size) std::snprintf(ascii, size, "%s", text);
    return ascii;
}
}  // namespace

void install_tables(const Register& data) {
    data("__p_type_syms", const_cast<res_sym*>(__p_type_syms));
    data("__p_class_syms", const_cast<res_sym*>(__p_class_syms));
}

void install_resolver(const Register& add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg("__res_ninit", &initialize);
    reg("__res_nclose", &close_state);
    reg("__res_nmkquery", &make_query);
    reg("__res_nquery", &lookup<false>);
    reg("__res_nsearch", &lookup<true>);
    reg("__res_nquerydomain", &domain_query);
    reg("__res_nsend", &send_query);
    reg("__res_isourserver", &is_server);
    reg("__sym_ston", &sym_ston);
    reg("__sym_ntos", &sym_ntos);
    reg("__sym_ntop", &sym_ntop);
    reg("__loc_aton", &loc_aton);
    reg("__loc_ntoa", &format_loc);
    reg("__p_secstodate", &date);
    reg(
        "__p_option", +[](unsigned long bit) {
            if (bit == android_edns) return "edns0";
            if (bit == 0x100000) return "no-tld-query";
            if (bit == 0x200000) return "dnssec";
            return p_option(bit);
        });
    reg("__p_time", &p_time);
    reg("__p_rcode", &p_rcode);
    reg("__p_fqnname", &p_fqnname);
    reg("__p_query", &p_query);
    reg(
        "__fp_nquery", +[](const Byte* packet, int len, FILE* f) {
            fp_nquery(packet, len, bionic_to_host_file(f));
        });
    reg(
        "__fp_query",
        +[](const Byte* packet, FILE* f) { fp_query(packet, bionic_to_host_file(f)); });
    reg(
        "__p_cdname", +[](const Byte* name, const Byte* msg, FILE* f) {
            return p_cdname(name, msg, bionic_to_host_file(f));
        });
    reg(
        "__p_cdnname", +[](const Byte* name, const Byte* msg, int len, FILE* f) {
            return p_cdnname(name, msg, len, bionic_to_host_file(f));
        });
    reg(
        "__p_fqname", +[](const Byte* name, const Byte* msg, FILE* f) {
            return p_fqname(name, msg, bionic_to_host_file(f));
        });
}
}  // namespace artlet::guest::dns
#pragma GCC diagnostic pop
