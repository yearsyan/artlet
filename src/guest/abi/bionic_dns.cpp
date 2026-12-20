#include "guest/abi/bionic_dns.hpp"
#include "guest/abi/bionic_files.hpp"

#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <cerrno>
#include <cstddef>
#include <netdb.h>
#include <resolv.h>
#ifdef __APPLE__
#include "guest/rewriter/imports.hpp"
#endif

namespace artlet::guest::dns {
int& host_error() {
    thread_local int value = 0;
    return value;
}

void set_error(int code) {
#ifdef __APPLE__
    a64::guest_errno = code;
#else
    errno = code;
#endif
}

// BSD compatibility functions remain part of the Android public ABI even
// when a host SDK marks its own copy deprecated.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
namespace {
// Both system resolvers implement the BIND wire-format API. Only the public
// message and record layouts are shared. Never pass a guest res_state to them.
static_assert(sizeof(ns_msg) == 80 && offsetof(ns_msg, _sections) == 32);
static_assert(sizeof(ns_rr) == 1048 && offsetof(ns_rr, type) == 1026 &&
              offsetof(ns_rr, rdata) == 1040);

template <auto Fn, bool Query = false, class Signature = decltype(Fn)>
struct Bridge;

template <auto Fn, bool Query, class Result, class... Args>
struct Bridge<Fn, Query, Result (*)(Args...)> {
    static Result run(Args... args) {
        const int saved = errno;
        errno = 0;
        int previous = 0;
        if constexpr (Query) {
            previous = h_errno;
            h_errno = 0;
        }
        auto rc = Fn(args...);
        int error = errno;
        if constexpr (Query) {
            host_error() = rc < 0 ? (h_errno ? h_errno : NO_RECOVERY) : 0;
            h_errno = previous;
        }
        errno = saved;
        if (rc < 0 && error) set_error(files::linux_error(error));
        return rc;
    }
};

template <auto Fn, bool Query, class Result, class... Args>
struct Bridge<Fn, Query, Result (*)(Args...) noexcept> : Bridge<Fn, Query, Result (*)(Args...)> {};

// AAPCS64 passes this 80-byte value indirectly. SysV x86_64 passes it
// directly on the stack. Do the by-value copy at the host boundary.
int message_flag(const ns_msg& msg, int index) {
    if (index < 0 || index >= ns_f_max) {
        set_error(EINVAL);
        return 0;
    }
    return ns_msg_getflag(msg, index);
}
}  // namespace

void install(const Register& add, bool arm64) {
    install_resolver(add);
    auto reg = [&](const char* key, auto fn) {
        add(key, reinterpret_cast<void*>(fn));
    };
    reg("__get_h_errno", +[] { return &host_error(); });
    reg("hstrerror", &::hstrerror);
    reg(
        "herror", +[](const char* prefix) {
            int old = h_errno;
            h_errno = host_error();
            ::herror(prefix);
            h_errno = old;
        });
    if (arm64)
        reg("ns_msg_getflag", &message_flag);
    else
        reg("ns_msg_getflag", +[](ns_msg msg, int index) { return message_flag(msg, index); });
    reg("res_init", &Bridge<&res_init, true>::run);
    reg("res_search", &Bridge<&res_search, true>::run);
    reg("res_query", &Bridge<&res_query, true>::run);
    reg("__res_querydomain", &Bridge<&res_querydomain, true>::run);
    reg("__res_send", &Bridge<&res_send, true>::run);
    reg("ns_initparse", &Bridge<&ns_initparse>::run);
    reg("ns_skiprr", &Bridge<&ns_skiprr>::run);
    reg("ns_parserr", &Bridge<&ns_parserr>::run);
    reg("ns_sprintrr", &Bridge<&ns_sprintrr>::run);
    reg("ns_sprintrrf", &Bridge<&ns_sprintrrf>::run);
    reg("ns_format_ttl", &Bridge<&ns_format_ttl>::run);
    reg("ns_name_ntol", &Bridge<&ns_name_ntol>::run);
    reg("ns_name_ntop", &Bridge<&ns_name_ntop>::run);
    reg("ns_name_pton", &Bridge<&ns_name_pton>::run);
    reg("ns_name_unpack", &Bridge<&ns_name_unpack>::run);
    reg("ns_name_pack", &Bridge<&ns_name_pack>::run);
    reg("ns_name_uncompress", &Bridge<&ns_name_uncompress>::run);
    reg("ns_name_compress", &Bridge<&ns_name_compress>::run);
    reg("ns_name_skip", &Bridge<&ns_name_skip>::run);
    reg("ns_makecanon", &Bridge<&ns_makecanon>::run);
    reg("ns_samename", &Bridge<&ns_samename>::run);
    reg("__dn_comp", &Bridge<&dn_comp>::run);
    reg("dn_expand", &Bridge<&dn_expand>::run);
    reg("__dn_skipname", &Bridge<&dn_skipname>::run);
    reg("res_mkquery", &Bridge<&res_mkquery>::run);
    reg("__res_hnok", &Bridge<&res_hnok>::run);
    reg("__res_dnok", &Bridge<&res_dnok>::run);
    reg("__res_ownok", &Bridge<&res_ownok>::run);
    reg("__res_mailok", &Bridge<&res_mailok>::run);
    reg("__res_nameinquery", &Bridge<&res_nameinquery>::run);
    reg("__res_queriesmatch", &Bridge<&res_queriesmatch>::run);
    reg("_getshort", &ns_get16);
    reg("_getlong", &ns_get32);
    reg("__putshort", &ns_put16);
    reg("__putlong", &ns_put32);
    reg("ns_get16", &ns_get16);
    reg("ns_get32", &ns_get32);
    reg("ns_put16", &ns_put16);
    reg("ns_put32", &ns_put32);
    reg("ns_name_rollback", &ns_name_rollback);
    reg("__dn_count_labels", &dn_count_labels);
    reg("__p_class", &p_class);
    reg("__p_type", &p_type);
    reg("__res_randomid", &res_randomid);
    reg("__res_close", &res_close);
    reg("inet_nsap_addr", &inet_nsap_addr);
    reg("inet_nsap_ntoa", &inet_nsap_ntoa);
}
#pragma GCC diagnostic pop
}  // namespace artlet::guest::dns
