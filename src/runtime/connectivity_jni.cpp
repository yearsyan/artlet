#include "connectivity_errno.hpp"
#include "host_network.hpp"
#include <sys/stat.h>

#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#if defined(__linux__)
#include <linux/filter.h>
#include <linux/tcp.h>
#endif
#include <netdb.h>
#include <netinet/in.h>
#include <resolv.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Host implementation of Android 17 framework-connectivity-jni loaded by
// android.net.NetworkUtils.<clinit>().
//
// Provides full asynchronous DNS resolution (android.net.DnsResolver.query / rawQuery ->
// resNetworkQuery / resNetworkSend / resNetworkResult / resNetworkCancel) over the host's
// thread-safe libresolv (res_nmkquery + res_nsend) with RFC 1035 wire synthesis fallback
// for localhost, numeric IPs, and /etc/hosts entries, while honoring Artlet's
// HostNetworkController offline and simulated-latency controls.

namespace {

#if defined(__APPLE__)
constexpr int kNoNetwork = 64;  // Android ENONET, absent on Darwin.
void close_resolver(res_state res) { res_ndestroy(res); }
#else
constexpr int kNoNetwork = ENONET;
void close_resolver(res_state res) { res_nclose(res); }
#endif

constexpr size_t kMaxDnsPacketSize = 8 * 1024;
constexpr uint64_t kNetworkHandleMagic = 0xcafed00dULL;
constexpr int kNetworkHandleMagicShift = 32;
constexpr int kDefaultActiveNetId = 100;
constexpr size_t kDnsWorkerCount = 4;

// Cached JNI handles populated in JNI_OnLoad.
jclass g_cls_file_descriptor = nullptr;
jmethodID g_ctor_file_descriptor = nullptr;
jfieldID g_fld_fd_descriptor = nullptr;

jclass g_cls_errno_exception = nullptr;
jmethodID g_ctor_errno_exception = nullptr;

jclass g_cls_network = nullptr;
jmethodID g_mid_from_network_handle = nullptr;

jclass g_cls_dns_response = nullptr;
jmethodID g_ctor_dns_response = nullptr;

jclass g_cls_tcp_repair_window = nullptr;
jmethodID g_ctor_tcp_repair_window = nullptr;

// Optional Artlet HostNetworkController hooks (absent in bare DEX mode).
jclass g_cls_host_net_ctrl = nullptr;
jmethodID g_mid_hnc_is_online = nullptr;
jmethodID g_mid_hnc_get_latency_ms = nullptr;
jmethodID g_mid_hnc_get_active_net_id = nullptr;

std::atomic<uint64_t> g_bound_proc_net_handle{0};
std::atomic<uint64_t> g_bound_dns_net_handle{0};

jclass find_global_class(JNIEnv* env, const char* name, bool optional = false) {
    jclass local = env->FindClass(name);
    if (!local) {
        if (optional) {
            env->ExceptionClear();
        }
        return nullptr;
    }
    jclass global = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    return global;
}

int get_java_fd(JNIEnv* env, jobject java_fd) {
    if (!java_fd || !g_fld_fd_descriptor) {
        return -1;
    }
    return env->GetIntField(java_fd, g_fld_fd_descriptor);
}

void set_java_fd(JNIEnv* env, jobject java_fd, int fd) {
    if (java_fd && g_fld_fd_descriptor) {
        env->SetIntField(java_fd, g_fld_fd_descriptor, fd);
    }
}

jobject create_java_fd(JNIEnv* env, int fd) {
    jobject obj = env->NewObject(g_cls_file_descriptor, g_ctor_file_descriptor);
    if (!obj) {
        return nullptr;
    }
    env->SetIntField(obj, g_fld_fd_descriptor, fd);
    return obj;
}

void throw_errno_exception(JNIEnv* env, const char* fn_name, int err_no) {
    if (env->ExceptionCheck()) {
        return;
    }
    if (!g_cls_errno_exception || !g_ctor_errno_exception) {
        jclass rte = env->FindClass("java/lang/RuntimeException");
        if (rte) {
            env->ThrowNew(rte, fn_name);
        }
        return;
    }
    jstring jfn = env->NewStringUTF(fn_name ? fn_name : "");
    jthrowable ex = static_cast<jthrowable>(
        env->NewObject(g_cls_errno_exception, g_ctor_errno_exception, jfn, static_cast<jint>(artlet::connectivity::android_errno(err_no))));
    env->DeleteLocalRef(jfn);
    if (ex) {
        env->Throw(ex);
        env->DeleteLocalRef(ex);
    }
}

void throw_class_msg(JNIEnv* env, const char* cls_name, const char* msg) {
    if (env->ExceptionCheck()) {
        return;
    }
    jclass cls = env->FindClass(cls_name);
    if (cls) {
        env->ThrowNew(cls, msg ? msg : "");
        env->DeleteLocalRef(cls);
    }
}

struct HostNetSnapshot {
    bool online = true;
    int32_t latency_ms = 0;
    int32_t active_net_id = kDefaultActiveNetId;
};

HostNetSnapshot query_host_network_snapshot(JNIEnv* env) {
    HostNetSnapshot snap;
    if (!g_cls_host_net_ctrl) {
        return snap;
    }
    if (g_mid_hnc_is_online) {
        snap.online = env->CallStaticBooleanMethod(g_cls_host_net_ctrl, g_mid_hnc_is_online) == JNI_TRUE;
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            snap.online = true;
        }
    }
    if (g_mid_hnc_get_latency_ms) {
        snap.latency_ms = env->CallStaticIntMethod(g_cls_host_net_ctrl, g_mid_hnc_get_latency_ms);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            snap.latency_ms = 0;
        }
    }
    if (g_mid_hnc_get_active_net_id) {
        int32_t nid = env->CallStaticIntMethod(g_cls_host_net_ctrl, g_mid_hnc_get_active_net_id);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (nid > 0) {
            snap.active_net_id = nid;
        }
    }
    return snap;
}

uint64_t make_network_handle(int32_t net_id) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(net_id)) << kNetworkHandleMagicShift) |
           kNetworkHandleMagic;
}

// ----------------------------------------------------------------------------
// RFC 1035 wire DNS response synthesis (used for localhost, IP literals, /etc/hosts)
// ----------------------------------------------------------------------------

void append_u16_be(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_u32_be(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

bool encode_dns_name(const std::string& domain, std::vector<uint8_t>& out) {
    size_t pos = 0;
    size_t len = domain.size();
    while (len > 0 && domain[len - 1] == '.') {
        --len;
    }
    while (pos < len) {
        size_t dot = domain.find('.', pos);
        if (dot == std::string::npos || dot > len) {
            dot = len;
        }
        size_t label_len = dot - pos;
        if (label_len == 0 || label_len > 63) {
            return false;
        }
        out.push_back(static_cast<uint8_t>(label_len));
        for (size_t i = pos; i < dot; ++i) {
            out.push_back(static_cast<uint8_t>(domain[i]));
        }
        pos = dot + 1;
    }
    out.push_back(0);
    return true;
}

bool build_synthetic_dns_response(const std::string& domain,
                                  uint16_t qclass,
                                  uint16_t qtype,
                                  uint8_t rcode,
                                  const std::vector<std::vector<uint8_t>>& rdata_list,
                                  std::vector<uint8_t>& out_packet) {
    out_packet.clear();
    out_packet.reserve(128 + rdata_list.size() * 32);

    // 12-byte RFC 1035 DNS Header.
    append_u16_be(out_packet, 0x1234);                                // ID
    append_u16_be(out_packet, static_cast<uint16_t>(0x8180 | (rcode & 0x0F)));  // QR=1, RD=1, RA=1
    append_u16_be(out_packet, 1);                                     // QDCOUNT
    append_u16_be(out_packet, static_cast<uint16_t>(rdata_list.size()));  // ANCOUNT
    append_u16_be(out_packet, 0);                                     // NSCOUNT
    append_u16_be(out_packet, 0);                                     // ARCOUNT

    // Question section at offset 12 (0x0C).
    if (!encode_dns_name(domain, out_packet)) {
        return false;
    }
    append_u16_be(out_packet, qtype);
    append_u16_be(out_packet, qclass);

    // Answer RRs referencing QNAME via compression pointer 0xC00C.
    for (const auto& rdata : rdata_list) {
        out_packet.push_back(0xC0);
        out_packet.push_back(0x0C);
        append_u16_be(out_packet, qtype);
        append_u16_be(out_packet, qclass);
        append_u32_be(out_packet, 60);  // TTL = 60s
        append_u16_be(out_packet, static_cast<uint16_t>(rdata.size()));
        out_packet.insert(out_packet.end(), rdata.begin(), rdata.end());
    }
    return true;
}

bool equals_ascii_ci(const std::string& a, const char* b) {
    size_t blen = std::strlen(b);
    if (a.size() != blen) return false;
    for (size_t i = 0; i < blen; ++i) {
        char ca = a[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (ca != b[i]) return false;
    }
    return true;
}

bool resolve_via_getaddrinfo(const std::string& domain,
                             int ns_type,
                             std::vector<std::vector<uint8_t>>& out_addrs) {
    out_addrs.clear();
    if (ns_type != ns_t_a && ns_type != ns_t_aaaa) {
        return false;
    }

    // Fast path for literal IP addresses.
    if (ns_type == ns_t_a) {
        in_addr v4{};
        if (::inet_pton(AF_INET, domain.c_str(), &v4) == 1) {
            const auto* p = reinterpret_cast<const uint8_t*>(&v4);
            out_addrs.emplace_back(p, p + 4);
            return true;
        }
    } else if (ns_type == ns_t_aaaa) {
        in6_addr v6{};
        if (::inet_pton(AF_INET6, domain.c_str(), &v6) == 1) {
            const auto* p = reinterpret_cast<const uint8_t*>(&v6);
            out_addrs.emplace_back(p, p + 16);
            return true;
        }
    }

    addrinfo hints{};
    hints.ai_family = (ns_type == ns_t_a) ? AF_INET : AF_INET6;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* res = nullptr;
    int rc = ::getaddrinfo(domain.c_str(), nullptr, &hints, &res);
    if (rc != 0 || !res) {
        return false;
    }
    for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
        if (ns_type == ns_t_a && p->ai_family == AF_INET && p->ai_addrlen >= sizeof(sockaddr_in)) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
            const auto* bytes = reinterpret_cast<const uint8_t*>(&sin->sin_addr);
            std::vector<uint8_t> entry(bytes, bytes + 4);
            if (std::find(out_addrs.begin(), out_addrs.end(), entry) == out_addrs.end()) {
                out_addrs.push_back(std::move(entry));
            }
        } else if (ns_type == ns_t_aaaa && p->ai_family == AF_INET6 &&
                   p->ai_addrlen >= sizeof(sockaddr_in6)) {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(p->ai_addr);
            const auto* bytes = reinterpret_cast<const uint8_t*>(&sin6->sin6_addr);
            std::vector<uint8_t> entry(bytes, bytes + 16);
            if (std::find(out_addrs.begin(), out_addrs.end(), entry) == out_addrs.end()) {
                out_addrs.push_back(std::move(entry));
            }
        }
    }
    ::freeaddrinfo(res);
    return !out_addrs.empty();
}

// ----------------------------------------------------------------------------
// Async DNS query tracking & bounded background worker pool
// ----------------------------------------------------------------------------

struct DnsQueryState {
    std::mutex mu;
    std::condition_variable cv;
    int write_fd = -1;
    bool cancelled = false;
    bool done = false;
    int err_no = 0;
    int rcode = 0;
    std::vector<uint8_t> answer;

    void complete_and_signal(int err, int out_rcode, std::vector<uint8_t>&& out_answer) {
        std::lock_guard<std::mutex> lock(mu);
        if (cancelled) {
            if (write_fd >= 0) {
                ::close(write_fd);
                write_fd = -1;
            }
            done = true;
            cv.notify_all();
            return;
        }
        err_no = err;
        rcode = out_rcode;
        answer = std::move(out_answer);
        done = true;
        if (write_fd >= 0) {
            uint8_t token = 1;
            // MSG_NOSIGNAL guarantees no SIGPIPE even if reader already closed.
            (void)::send(write_fd, &token, 1, MSG_NOSIGNAL);
            ::close(write_fd);
            write_fd = -1;
        }
        cv.notify_all();
    }

    void cancel_locked_close_writer() {
        std::lock_guard<std::mutex> lock(mu);
        cancelled = true;
        if (write_fd >= 0) {
            ::close(write_fd);
            write_fd = -1;
        }
        cv.notify_all();
    }
};

class DnsWorkerPool {
public:
    void enqueue(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ensure_started_locked();
            tasks_.push_back(std::move(task));
        }
        cv_.notify_one();
    }

private:
    void ensure_started_locked() {
        if (started_) return;
        started_ = true;
        for (size_t i = 0; i < kDnsWorkerCount; ++i) {
            std::thread([this]() { worker_loop(); }).detach();
        }
    }

    void worker_loop() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this]() { return !tasks_.empty(); });
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            if (task) {
                task();
            }
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    bool started_ = false;
};

DnsWorkerPool& dns_worker_pool() {
    static auto* pool = new DnsWorkerPool();
    return *pool;
}

std::mutex& pending_queries_mutex() {
    static auto* mu = new std::mutex();
    return *mu;
}

std::unordered_map<int, std::shared_ptr<DnsQueryState>>& pending_queries_map() {
    static auto* map = new std::unordered_map<int, std::shared_ptr<DnsQueryState>>();
    return *map;
}

void run_dns_name_query(const std::shared_ptr<DnsQueryState>& state,
                        std::string domain,
                        int ns_class,
                        int ns_type,
                        int32_t latency_ms) {
    if (latency_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(latency_ms));
    }

    // Localhost & numeric IP fast path for IN A / IN AAAA.
    if (ns_class == ns_c_in && (ns_type == ns_t_a || ns_type == ns_t_aaaa)) {
        if (equals_ascii_ci(domain, "localhost") || equals_ascii_ci(domain, "localhost.")) {
            std::vector<std::vector<uint8_t>> addrs;
            if (ns_type == ns_t_a) {
                addrs.push_back({127, 0, 0, 1});
            } else {
                addrs.push_back({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
            }
            std::vector<uint8_t> pkt;
            if (build_synthetic_dns_response(domain, static_cast<uint16_t>(ns_class),
                                             static_cast<uint16_t>(ns_type), 0, addrs, pkt)) {
                state->complete_and_signal(0, 0, std::move(pkt));
                return;
            }
        } else {
            in_addr v4{};
            in6_addr v6{};
            bool is_ip_literal = (::inet_pton(AF_INET, domain.c_str(), &v4) == 1) ||
                                 (::inet_pton(AF_INET6, domain.c_str(), &v6) == 1);
            if (is_ip_literal) {
                std::vector<std::vector<uint8_t>> addrs;
                resolve_via_getaddrinfo(domain, ns_type, addrs);
                std::vector<uint8_t> pkt;
                if (build_synthetic_dns_response(domain, static_cast<uint16_t>(ns_class),
                                                 static_cast<uint16_t>(ns_type), 0, addrs, pkt)) {
                    state->complete_and_signal(0, 0, std::move(pkt));
                    return;
                }
            }
        }
    }

    // Perform authentic DNS wire query via the host thread-safe libresolv (res_nmkquery + res_nsend).
    // Unlike res_nquery(), res_nsend() returns the full wire DNS answer even when RCODE=NOERROR
    // with ANCOUNT=0 (e.g., AAAA or TYPE_HTTPS on IPv4-only hosts) or RCODE=NXDOMAIN.
    struct __res_state res{};
    if (res_ninit(&res) == 0) {
        res.retrans = 2;
        res.retry = 2;
        std::vector<uint8_t> query_buf(1024);
        int qlen = res_nmkquery(&res, ns_o_query, domain.c_str(), ns_class, ns_type, nullptr, 0,
                                nullptr, query_buf.data(), static_cast<int>(query_buf.size()));
        if (qlen > 0) {
            std::vector<uint8_t> ans_buf(kMaxDnsPacketSize);
            int alen = res_nsend(&res, query_buf.data(), qlen, ans_buf.data(),
                                 static_cast<int>(ans_buf.size()));
            close_resolver(&res);
            if (alen >= 12) {
                int rcode = ans_buf[3] & 0x0F;
                // If upstream DNS returned NXDOMAIN for A/AAAA, check /etc/hosts via getaddrinfo.
                if (rcode == 3 && ns_class == ns_c_in && (ns_type == ns_t_a || ns_type == ns_t_aaaa)) {
                    std::vector<std::vector<uint8_t>> addrs;
                    if (resolve_via_getaddrinfo(domain, ns_type, addrs)) {
                        std::vector<uint8_t> pkt;
                        if (build_synthetic_dns_response(domain, static_cast<uint16_t>(ns_class),
                                                         static_cast<uint16_t>(ns_type), 0, addrs,
                                                         pkt)) {
                            state->complete_and_signal(0, 0, std::move(pkt));
                            return;
                        }
                    }
                }
                ans_buf.resize(static_cast<size_t>(alen));
                state->complete_and_signal(0, rcode, std::move(ans_buf));
                return;
            }
        } else {
            close_resolver(&res);
        }
    }

    // Fallback to host NSS / getaddrinfo for A/AAAA if /etc/resolv.conf was unreachable.
    if (ns_class == ns_c_in && (ns_type == ns_t_a || ns_type == ns_t_aaaa)) {
        std::vector<std::vector<uint8_t>> addrs;
        if (resolve_via_getaddrinfo(domain, ns_type, addrs)) {
            std::vector<uint8_t> pkt;
            if (build_synthetic_dns_response(domain, static_cast<uint16_t>(ns_class),
                                             static_cast<uint16_t>(ns_type), 0, addrs, pkt)) {
                state->complete_and_signal(0, 0, std::move(pkt));
                return;
            }
        }
    }

    state->complete_and_signal(ETIMEDOUT, 0, {});
}

void run_dns_raw_send(const std::shared_ptr<DnsQueryState>& state,
                      std::vector<uint8_t> raw_query,
                      int32_t latency_ms) {
    if (latency_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(latency_ms));
    }

    struct __res_state res{};
    if (res_ninit(&res) != 0) {
        state->complete_and_signal(kNoNetwork, 0, {});
        return;
    }
    res.retrans = 2;
    res.retry = 2;

    std::vector<uint8_t> ans_buf(kMaxDnsPacketSize);
    int alen = res_nsend(&res, raw_query.data(), static_cast<int>(raw_query.size()),
                         ans_buf.data(), static_cast<int>(ans_buf.size()));
    int saved_errno = errno;
    close_resolver(&res);

    if (alen < 12) {
        state->complete_and_signal(saved_errno != 0 ? saved_errno : ETIMEDOUT, 0, {});
        return;
    }
    int rcode = ans_buf[3] & 0x0F;
    ans_buf.resize(static_cast<size_t>(alen));
    state->complete_and_signal(0, rcode, std::move(ans_buf));
}

int allocate_query_fd(std::shared_ptr<DnsQueryState>& out_state) {
    int fds[2] = {-1, -1};
#if defined(__APPLE__)
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -errno;
    for (int fd : fds) {
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
            const int error = errno;
            ::close(fds[0]);
            ::close(fds[1]);
            return -error;
        }
    }
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fds) != 0) {
        return -errno;
    }
#endif
    auto state = std::make_shared<DnsQueryState>();
    state->write_fd = fds[1];
    {
        std::lock_guard<std::mutex> lock(pending_queries_mutex());
        pending_queries_map()[fds[0]] = state;
    }
    out_state = std::move(state);
    return fds[0];
}

// ----------------------------------------------------------------------------
// JNI implementations of android.net.NetworkUtils native methods
// ----------------------------------------------------------------------------

jboolean jni_bindProcessToNetworkHandle(JNIEnv*, jclass, jlong net_handle) {
    return artlet::connectivity::bind(net_handle, false) == 0;
}

jlong jni_getBoundNetworkHandleForProcess(JNIEnv*, jclass) {
    return static_cast<jlong>(g_bound_proc_net_handle.load(std::memory_order_relaxed));
}

jboolean jni_bindProcessToNetworkForHostResolutionHandle(JNIEnv*, jclass, jlong net_handle) {
    return artlet::connectivity::bind(net_handle, true) == 0;
}

jint jni_bindSocketToNetworkHandle(JNIEnv* env, jclass, jobject java_fd, jlong handle) {
    int fd = get_java_fd(env, java_fd);
    return artlet::connectivity::socket_network(handle, fd);
}

void jni_attachDropAllBPFFilter(JNIEnv* env, jclass, jobject java_fd) {
    int fd = get_java_fd(env, java_fd);
    if (fd < 0) {
        throw_class_msg(env, "java/net/SocketException", "Bad file descriptor");
        return;
    }
#if defined(__linux__)
    static const sock_filter filter_code[] = {
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    static const sock_fprog filter = {
        1,
        const_cast<sock_filter*>(filter_code),
    };
    if (::setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof(filter)) != 0) {
        throw_class_msg(env, "java/net/SocketException", std::strerror(errno));
    }
#else
    throw_class_msg(env, "java/net/SocketException", "Linux socket filters unavailable");
#endif
}

void jni_detachBPFFilter(JNIEnv* env, jclass, jobject java_fd) {
    int fd = get_java_fd(env, java_fd);
    if (fd < 0) {
        throw_class_msg(env, "java/net/SocketException", "Bad file descriptor");
        return;
    }
#if defined(__linux__)
    int optval = 0;
    if (::setsockopt(fd, SOL_SOCKET, SO_DETACH_FILTER, &optval, sizeof(optval)) != 0) {
        throw_class_msg(env, "java/net/SocketException", std::strerror(errno));
    }
#else
    throw_class_msg(env, "java/net/SocketException", "Linux socket filters unavailable");
#endif
}

jobject jni_getTcpRepairWindow(JNIEnv* env, jclass, jobject java_fd) {
    if (!java_fd) {
        throw_class_msg(env, "java/lang/NullPointerException", "fd is null");
        return nullptr;
    }
    if (!g_cls_tcp_repair_window || !g_ctor_tcp_repair_window) {
        throw_errno_exception(env, "getTcpRepairWindow", ENOSYS);
        return nullptr;
    }
    int fd = get_java_fd(env, java_fd);
#if defined(__linux__)
    tcp_repair_window trw{};
    socklen_t size = sizeof(trw);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_REPAIR_WINDOW, &trw, &size) == -1) {
        throw_errno_exception(env, "getsockopt : TCP_REPAIR_WINDOW", errno);
        return nullptr;
    }
    tcp_info ti{};
    socklen_t ti_size = sizeof(ti);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &ti_size) == -1) {
        throw_errno_exception(env, "getsockopt : TCP_INFO", errno);
        return nullptr;
    }
    return env->NewObject(g_cls_tcp_repair_window, g_ctor_tcp_repair_window,
                          static_cast<jint>(trw.snd_wl1), static_cast<jint>(trw.snd_wnd),
                          static_cast<jint>(trw.max_window), static_cast<jint>(trw.rcv_wnd),
                          static_cast<jint>(trw.rcv_wup), static_cast<jint>(ti.tcpi_rcv_wscale));
#else
    throw_errno_exception(env, "getTcpRepairWindow", fd < 0 ? EBADF : ENOTSUP);
    return nullptr;
#endif
}

jobject jni_resNetworkQuery(JNIEnv* env, jclass, jlong handle, jstring dname,
                            jint ns_class, jint ns_type, jint flags) {
    if (!dname) {
        throw_class_msg(env, "java/lang/NullPointerException", "dname is null");
        return nullptr;
    }
    auto name = env->GetStringUTFChars(dname, nullptr);
    if (!name) return nullptr;
    int fd = artlet::connectivity::query(handle, name, ns_class, ns_type, flags);
    env->ReleaseStringUTFChars(dname, name);
    if (fd < 0) throw_errno_exception(env, "resNetworkQuery", -fd);
    return fd < 0 ? nullptr : create_java_fd(env, fd);
}

jobject jni_resNetworkSend(JNIEnv* env, jclass, jlong handle, jbyteArray msg, jint len, jint flags) {
    if (!msg || len < 0 || len > env->GetArrayLength(msg) || len > 65535) {
        throw_errno_exception(env, "resNetworkSend", EINVAL);
        return nullptr;
    }
    std::vector<uint8_t> packet(len);
    if (len) env->GetByteArrayRegion(msg, 0, len, reinterpret_cast<jbyte*>(packet.data()));
    if (env->ExceptionCheck()) return nullptr;
    int fd = artlet::connectivity::send_query(handle, packet.data(), len, flags);
    if (fd < 0) throw_errno_exception(env, "resNetworkSend", -fd);
    return fd < 0 ? nullptr : create_java_fd(env, fd);
}

jobject jni_resNetworkResult(JNIEnv* env, jclass, jobject java_fd) {
    int fd = get_java_fd(env, java_fd);
    set_java_fd(env, java_fd, -1);
    int rcode = 0;
    uint8_t packet[kMaxDnsPacketSize];
    int len = artlet::connectivity::result(fd, &rcode, packet, sizeof(packet));
    if (len < 0) {
        throw_errno_exception(env, "resNetworkResult", -len);
        return nullptr;
    }
    auto answer = env->NewByteArray(len);
    if (!answer) return nullptr;
    env->SetByteArrayRegion(answer, 0, len, reinterpret_cast<const jbyte*>(packet));
    return env->NewObject(g_cls_dns_response, g_ctor_dns_response, answer, jint(rcode));
}

void jni_resNetworkCancel(JNIEnv* env, jclass, jobject java_fd) {
    int fd = get_java_fd(env, java_fd);
    set_java_fd(env, java_fd, -1);
    artlet::connectivity::cancel(fd);
}

jobject jni_getDnsNetwork(JNIEnv* env, jclass) {
    HostNetSnapshot net = query_host_network_snapshot(env);
    if (!net.online) {
        throw_errno_exception(env, "getDnsNetwork", kNoNetwork);
        return nullptr;
    }
    uint64_t handle = g_bound_dns_net_handle.load(std::memory_order_relaxed);
    if (handle == 0) {
        handle = g_bound_proc_net_handle.load(std::memory_order_relaxed);
    }
    if (handle == 0) {
        handle = make_network_handle(net.active_net_id);
    }
    return env->CallStaticObjectMethod(g_cls_network, g_mid_from_network_handle,
                                       static_cast<jlong>(handle));
}

void jni_setsockoptBytes(JNIEnv* env,
                         jclass,
                         jobject java_fd,
                         jint level,
                         jint option,
                         jbyteArray java_bytes) {
    if (!java_bytes) {
        throw_class_msg(env, "java/lang/NullPointerException", "value is null");
        return;
    }
    int sock = get_java_fd(env, java_fd);
    jsize len = env->GetArrayLength(java_bytes);
    jbyte* elems = env->GetByteArrayElements(java_bytes, nullptr);
    if (!elems) {
        return;
    }
    int rc = ::setsockopt(sock, level, option, elems, static_cast<socklen_t>(len));
    int saved_errno = errno;
    env->ReleaseByteArrayElements(java_bytes, elems, JNI_ABORT);
    if (rc != 0) {
        throw_errno_exception(env, "setsockoptBytes", saved_errno);
    }
}

jboolean jni_isKernel64Bit(JNIEnv*, jclass) {
    return sizeof(void*) == 8 ? JNI_TRUE : JNI_FALSE;
}

jboolean jni_isKernelX86(JNIEnv*, jclass) {
#if defined(__x86_64__) || defined(__i386__)
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

jlong jni_getSocketCookie(JNIEnv* env, jclass, jobject java_fd) {
    int sock = get_java_fd(env, java_fd);
#if defined(__linux__)
    uint64_t cookie = 0;
    socklen_t cookie_len = sizeof(cookie);
    if (::getsockopt(sock, SOL_SOCKET, SO_COOKIE, &cookie, &cookie_len) != 0) {
        throw_errno_exception(env, "getSocketCookie", errno);
        return 0;
    }
    if (cookie_len != sizeof(cookie)) {
        throw_errno_exception(env, "getSocketCookie", 523);  // EBADCOOKIE
        return 0;
    }
    return static_cast<jlong>(cookie);
#else
    throw_errno_exception(env, "getSocketCookie", sock < 0 ? EBADF : ENOTSUP);
    return 0;
#endif
}

// clang-format off
static const JNINativeMethod g_network_util_methods[] = {
    {const_cast<char*>("bindProcessToNetworkHandle"), const_cast<char*>("(J)Z"), reinterpret_cast<void*>(jni_bindProcessToNetworkHandle)},
    {const_cast<char*>("getBoundNetworkHandleForProcess"), const_cast<char*>("()J"), reinterpret_cast<void*>(jni_getBoundNetworkHandleForProcess)},
    {const_cast<char*>("bindProcessToNetworkForHostResolutionHandle"), const_cast<char*>("(J)Z"), reinterpret_cast<void*>(jni_bindProcessToNetworkForHostResolutionHandle)},
    {const_cast<char*>("bindSocketToNetworkHandle"), const_cast<char*>("(Ljava/io/FileDescriptor;J)I"), reinterpret_cast<void*>(jni_bindSocketToNetworkHandle)},
    {const_cast<char*>("attachDropAllBPFFilter"), const_cast<char*>("(Ljava/io/FileDescriptor;)V"), reinterpret_cast<void*>(jni_attachDropAllBPFFilter)},
    {const_cast<char*>("detachBPFFilter"), const_cast<char*>("(Ljava/io/FileDescriptor;)V"), reinterpret_cast<void*>(jni_detachBPFFilter)},
    {const_cast<char*>("getTcpRepairWindow"), const_cast<char*>("(Ljava/io/FileDescriptor;)Landroid/net/connectivity/android/net/TcpRepairWindow;"), reinterpret_cast<void*>(jni_getTcpRepairWindow)},
    {const_cast<char*>("resNetworkSend"), const_cast<char*>("(J[BII)Ljava/io/FileDescriptor;"), reinterpret_cast<void*>(jni_resNetworkSend)},
    {const_cast<char*>("resNetworkQuery"), const_cast<char*>("(JLjava/lang/String;III)Ljava/io/FileDescriptor;"), reinterpret_cast<void*>(jni_resNetworkQuery)},
    {const_cast<char*>("resNetworkResult"), const_cast<char*>("(Ljava/io/FileDescriptor;)Landroid/net/DnsResolver$DnsResponse;"), reinterpret_cast<void*>(jni_resNetworkResult)},
    {const_cast<char*>("resNetworkCancel"), const_cast<char*>("(Ljava/io/FileDescriptor;)V"), reinterpret_cast<void*>(jni_resNetworkCancel)},
    {const_cast<char*>("getDnsNetwork"), const_cast<char*>("()Landroid/net/Network;"), reinterpret_cast<void*>(jni_getDnsNetwork)},
    {const_cast<char*>("setsockoptBytes"), const_cast<char*>("(Ljava/io/FileDescriptor;II[B)V"), reinterpret_cast<void*>(jni_setsockoptBytes)},
    {const_cast<char*>("isKernel64Bit"), const_cast<char*>("()Z"), reinterpret_cast<void*>(jni_isKernel64Bit)},
    {const_cast<char*>("isKernelX86"), const_cast<char*>("()Z"), reinterpret_cast<void*>(jni_isKernelX86)},
    {const_cast<char*>("getSocketCookie"), const_cast<char*>("(Ljava/io/FileDescriptor;)J"), reinterpret_cast<void*>(jni_getSocketCookie)},
};
// clang-format on

}  // namespace

namespace artlet::connectivity {
namespace {
JavaVM* host_vm = nullptr;

HostNetSnapshot snapshot() {
    JNIEnv* env = nullptr;
    if (!host_vm) return {};
    bool detach = host_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED;
    if (detach && host_vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) != JNI_OK)
        return {};
    auto net = env ? query_host_network_snapshot(env) : HostNetSnapshot{};
    if (detach) host_vm->DetachCurrentThread();
    return net;
}

int validate(uint64_t handle, const HostNetSnapshot& net, bool lookup) {
    if (handle && uint32_t(handle) != kNetworkHandleMagic) return -EINVAL;
    if ((lookup || handle) && !net.online) return -kNoNetwork;
    if (handle && handle != make_network_handle(net.active_net_id)) return -kNoNetwork;
    return 0;
}

struct SocketState {
    uint64_t network = 0;
    uint32_t tag = 0, uid = 0;
    dev_t device = 0;
    ino_t inode = 0;
};

template<class F>
int edit_socket(int fd, F edit) {
    int type;
    socklen_t len = sizeof(type);
    struct stat st{};
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) || fstat(fd, &st))
        return -android_errno(errno);
    // A reused descriptor must not inherit the previous socket's tag.
    static std::mutex mu;
    static std::unordered_map<int, SocketState> sockets;
    std::lock_guard lock(mu);
    auto& state = sockets[fd];
    if (state.device != st.st_dev || state.inode != st.st_ino)
        state = {0, 0, 0, st.st_dev, st.st_ino};
    edit(state);
    if (!state.network && !state.tag && !state.uid) sockets.erase(fd);
    return 0;
}

std::shared_ptr<DnsQueryState> take(int fd) {
    std::lock_guard lock(pending_queries_mutex());
    auto node = pending_queries_map().extract(fd);
    if (!node) return {};
    ::close(fd);
    return std::move(node.mapped());
}
}  // namespace

void initialize(JNIEnv* env) {
    static std::once_flag once;
    std::call_once(once, [env] {
        env->GetJavaVM(&host_vm);
        // Optional integration with Artlet's HostNetworkController.
        g_cls_host_net_ctrl = find_global_class(env, "dev/artlet/services/HostNetworkController", true);
        if (g_cls_host_net_ctrl) {
            g_mid_hnc_is_online = env->GetStaticMethodID(g_cls_host_net_ctrl, "isOnline", "()Z");
            if (!g_mid_hnc_is_online) env->ExceptionClear();
            g_mid_hnc_get_latency_ms = env->GetStaticMethodID(g_cls_host_net_ctrl, "getLatencyMs", "()I");
            if (!g_mid_hnc_get_latency_ms) env->ExceptionClear();
            g_mid_hnc_get_active_net_id = env->GetStaticMethodID(g_cls_host_net_ctrl, "getActiveNetId", "()I");
            if (!g_mid_hnc_get_active_net_id) env->ExceptionClear();
        }
    });
}

int check(uint64_t handle, bool lookup) {
    return validate(handle, snapshot(), lookup);
}

int bind(uint64_t handle, bool dns) {
    if (int error = check(handle)) return error;
    (dns ? g_bound_dns_net_handle : g_bound_proc_net_handle).store(handle);
    return 0;
}

uint64_t bound(bool dns) {
    return (dns ? g_bound_dns_net_handle : g_bound_proc_net_handle).load();
}

int socket_network(uint64_t handle, int fd) {
    if (int error = check(handle)) return error;
    return edit_socket(fd, [=](auto& s) { s.network = handle; });
}

int tag_socket(int fd, uint32_t tag, uint32_t uid, bool remove) {
    return edit_socket(fd, [=](auto& s) {
        s.tag = remove ? 0 : tag;
        s.uid = remove ? 0 : uid;
    });
}

int query(uint64_t handle, const char* name, int cls, int type, uint32_t flags) {
    if (!name || !*name || (flags & ~7u)) return -EINVAL;
    auto net = snapshot();
    if (validate(handle, net, true)) return -kNoNetwork;
    std::shared_ptr<DnsQueryState> state;
    int fd = allocate_query_fd(state);
    if (fd < 0) return -android_errno(-fd);
    dns_worker_pool().enqueue([state, domain = std::string(name), cls, type, net]() mutable {
        run_dns_name_query(state, std::move(domain), cls, type, net.latency_ms);
    });
    return fd;
}

int send_query(uint64_t handle, const uint8_t* msg, size_t size, uint32_t flags) {
    if (!msg || size < 12 || size > 65535 || (flags & ~7u)) return -EINVAL;
    auto net = snapshot();
    if (validate(handle, net, true)) return -kNoNetwork;
    std::shared_ptr<DnsQueryState> state;
    int fd = allocate_query_fd(state);
    if (fd < 0) return -android_errno(-fd);
    dns_worker_pool().enqueue([state, packet = std::vector<uint8_t>(msg, msg + size), net]() mutable {
        run_dns_raw_send(state, std::move(packet), net.latency_ms);
    });
    return fd;
}

int result(int fd, int* rcode, uint8_t* buffer, size_t capacity) {
    auto state = take(fd);
    if (!state) return -EBADF;
    if (!rcode || !buffer) {
        state->cancel_locked_close_writer();
        return -EINVAL;
    }
    std::unique_lock lock(state->mu);
    state->cv.wait(lock, [&] { return state->done || state->cancelled; });
    if (state->cancelled) return -android_errno(ECANCELED);
    if (state->err_no) return -android_errno(state->err_no);
    if (state->answer.size() > capacity) return -android_errno(EMSGSIZE);
    *rcode = state->rcode;
    std::memcpy(buffer, state->answer.data(), state->answer.size());
    return int(state->answer.size());
}

void cancel(int fd) {
    if (auto state = take(fd)) state->cancel_locked_close_writer();
}
}  // namespace artlet::connectivity

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }

    jclass net_utils_cls = env->FindClass("android/net/NetworkUtils");
    if (!net_utils_cls) {
        return JNI_ERR;
    }
    if (env->RegisterNatives(
            net_utils_cls, g_network_util_methods,
            static_cast<jint>(sizeof(g_network_util_methods) / sizeof(g_network_util_methods[0]))) < 0) {
        env->DeleteLocalRef(net_utils_cls);
        return JNI_ERR;
    }
    env->DeleteLocalRef(net_utils_cls);

    g_cls_file_descriptor = find_global_class(env, "java/io/FileDescriptor");
    if (!g_cls_file_descriptor) return JNI_ERR;
    g_ctor_file_descriptor = env->GetMethodID(g_cls_file_descriptor, "<init>", "()V");
    g_fld_fd_descriptor = env->GetFieldID(g_cls_file_descriptor, "descriptor", "I");
    if (!g_ctor_file_descriptor || !g_fld_fd_descriptor) return JNI_ERR;

    g_cls_errno_exception = find_global_class(env, "android/system/ErrnoException");
    if (!g_cls_errno_exception) return JNI_ERR;
    g_ctor_errno_exception = env->GetMethodID(g_cls_errno_exception, "<init>", "(Ljava/lang/String;I)V");
    if (!g_ctor_errno_exception) return JNI_ERR;

    g_cls_network = find_global_class(env, "android/net/Network");
    if (!g_cls_network) return JNI_ERR;
    g_mid_from_network_handle =
        env->GetStaticMethodID(g_cls_network, "fromNetworkHandle", "(J)Landroid/net/Network;");
    if (!g_mid_from_network_handle) return JNI_ERR;

    g_cls_dns_response = find_global_class(env, "android/net/DnsResolver$DnsResponse");
    if (!g_cls_dns_response) return JNI_ERR;
    g_ctor_dns_response = env->GetMethodID(g_cls_dns_response, "<init>", "([BI)V");
    if (!g_ctor_dns_response) return JNI_ERR;

    g_cls_tcp_repair_window =
        find_global_class(env, "android/net/connectivity/android/net/TcpRepairWindow", true);
    if (g_cls_tcp_repair_window) {
        g_ctor_tcp_repair_window = env->GetMethodID(g_cls_tcp_repair_window, "<init>", "(IIIIII)V");
        if (!g_ctor_tcp_repair_window) {
            env->ExceptionClear();
        }
    }

    artlet::connectivity::initialize(env);

    return JNI_VERSION_1_6;
}
