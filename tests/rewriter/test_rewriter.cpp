#include "guest/rewriter/code.hpp"
#include "guest/rewriter/rewriter.hpp"
#include "guest/rewriter/jni.hpp"
#include "guest/rewriter/platform.hpp"
#include "guest/abi/guest_tls.hpp"
#include "platform/guest_memory.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <regex.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

using namespace artlet;
using namespace artlet::guest;
using namespace artlet::guest::a64;

extern "C" {
uint64_t test_loop(uint64_t n);
extern const std::byte test_pc[], test_syscall[], test_tls[], test_indirect[],
                       test_register_edges[], test_exclusive[], test_pair[], test_platform[], test_trap[], test_pac[],
                       test_pac_hints[], test_xpaclri[], test_critical_sum10[],
                       test_tlsdesc_call[], test_end[];
}

#define CHECK(x) do { if (!(x)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::abort(); \
} } while (0)

template<typename Fn>
double median_ns(Fn fn, unsigned repeats) {
    std::vector<double> ns;
    for (int i = 0; i < 15; ++i) {
        auto start = std::chrono::steady_clock::now();
        for (unsigned j = 0; j < repeats; ++j) fn();
        auto elapsed = std::chrono::steady_clock::now() - start;
        ns.push_back(std::chrono::duration<double, std::nano>(elapsed).count() / repeats);
    }
    std::sort(ns.begin(), ns.end());
    return ns[ns.size()/2];
}

void check_decoder_reuse() {
    auto decoder = std::make_unique<Decoder>();
    std::string error;
    Code code;
    auto translate = [&](const uint32_t* insns, size_t count) {
        code.clear();
        error.clear();
        return decoder->translate(reinterpret_cast<uintptr_t>(insns), count * 4, code, error);
    };

    const uint32_t simple[]{0x91000820, 0xf9400820, 0xa9400440, 0xd2800020, 0xaa0103e0};
    CHECK(translate(simple, std::size(simple)));
    CHECK(std::equal(std::begin(simple), std::end(simple), code.begin() + 1));
    // Exercise each explicit x18 operand, including LDP's second result
    // and the third register of a logical instruction.
    for (uint32_t op : {0x91000832u, 0xf9400a40u, 0xa9404840u, 0xd2800032u, 0xaa1203e0u}) {
        CHECK(translate(&op, 1));
        CHECK(code[1] != op);
    }

    // ADD and SVC #1 collide in the direct-mapped cache. A tag mismatch
    // must still reach the system-instruction rejection path.
    constexpr uint32_t add = 0x9110a1c9, svc = 0xd4000021;
    static_assert((add * 0x9e3779b1u >> 16) == (svc * 0x9e3779b1u >> 16));
    const uint32_t insns[]{add, add, svc};
    CHECK(translate(insns, 2));
    CHECK(code[1] == add && code[2] == add);
    CHECK(!translate(insns, 3) && !error.empty());
    const uint32_t udf = 0;
    CHECK(!translate(&udf, 1) && !error.empty());

    // Identical ADR words at different addresses must materialize their own
    // PC. Exercise this immediately after failed decodes and a cache hit.
    const uint32_t sequence[]{add, 0x10000000, add, 0x10000000};
    for (size_t offset : {0u, 2u}) {
        CHECK(translate(sequence + offset, 2));
        Code address;
        constant(address, 0, reinterpret_cast<uintptr_t>(sequence + offset + 1));
        CHECK(code.size() >= address.size() + 2);
        CHECK(std::equal(address.begin(), address.end(), code.begin() + 2));
    }
}

// A surviving branch must not jump into its old target after replacement.
static void check_code_retirement() {
    Rewriter jit;
    std::string error;
    uint32_t words[]{0x14000001, 0x52800020, 0xd65f03c0}; // b +4, mov w0,#1, ret
    auto code = std::as_bytes(std::span(words));
    auto pc = reinterpret_cast<uintptr_t>(words);
    CHECK(jit.add_code(code.first(4), error));
    size_t watermark = 0;
    for (unsigned i = 1; i <= 64; ++i) {
        words[1] = 0x52800000 | (i << 5);
        CHECK(jit.add_code(code.subspan(4), error));
        Result result{};
        CHECK(jit.invoke(pc, {}, &result, error) && result.x0 == i);
        CHECK(jit.invoke(pc, {}, &result, error) && result.x0 == i);
        if (i == 1) watermark = jit.stats().used_bytes;
        CHECK(jit.stats().used_bytes == watermark);
        jit.remove_code(pc + 4, pc + sizeof(words));
        CHECK(!jit.contains(pc + 4) && jit.stats().blocks == 1);
        CHECK(!jit.invoke(pc, {}, &result, error));
    }
}

static void check_indirect_retirement() {
    Rewriter jit;
    std::string error;
    uint32_t words[]{0xd61f0000, 0x52800020, 0xd65f03c0, 0x52800040, 0xd65f03c0};
    const auto pc = uintptr_t(words);
    CHECK(jit.add_code(std::as_bytes(std::span(words)), error));
    auto branch = [&](uintptr_t target, unsigned expected) {
        Arguments args;
        args.x[0] = target;
        Result result{};
        CHECK(jit.invoke(pc, args, &result, error) && result.x0 == expected);
    };
    for (unsigned i = 0; i < 3; ++i) {
        branch(pc + 4, 1);
        branch(pc + 12, 2);
    }
    jit.invalidate_code(pc + 4, pc + 8);
    words[1] = 0x52800060; // mov w0, #3
    branch(pc + 4, 3);
    branch(pc + 4, 3);
    jit.remove_code(pc + 4, pc + 12);
    branch(pc + 12, 2);
    Arguments args;
    args.x[0] = pc + 4;
    CHECK(!jit.invoke(pc, args, nullptr, error));
}

int main() {
    check_decoder_reuse();
    check_code_retirement();
    check_indirect_retirement();
    auto start = reinterpret_cast<uintptr_t>(&test_loop);
    auto size = reinterpret_cast<uintptr_t>(test_end) - start;
    CHECK(size > 32 && size <= 4096);
    pal::GuestMemoryRegion source;
    std::string err;
    auto page = size_t(getpagesize());
    CHECK(pal::GuestMemoryRegion::reserve(page, page, &source, &err));
    CHECK(source.make_writable(0, page, &err));
    std::memcpy(source.base(), reinterpret_cast<void*>(start), size);
    CHECK(source.protect(0, page, pal::MemProt::Read, &err));
    auto base = reinterpret_cast<uintptr_t>(source.base());
    auto pc = [&](const std::byte* f) { return base + reinterpret_cast<uintptr_t>(f) - start; };
    Rewriter jit;
    std::span code(reinterpret_cast<const std::byte*>(source.base()), size);
    CHECK(jit.add_code(code, err));
    CHECK(!jit.add_code(code, err));
    auto run = [&](uintptr_t at, uint64_t arg = 0) {
        Result result{};
        Arguments args;
        args.x[0] = arg;
        std::string error;
        if (!jit.invoke(at, args, &result, error)) {
            std::fprintf(stderr, "unexpected failure: %s\n", error.c_str());
            std::abort();
        }
        return result.x0;
    };
    for (int i = 0; i < 2; ++i) {
        CHECK(run(pc(test_pc)) == 42);
        CHECK(run(pc(test_register_edges)) == 3);
        CHECK(run(pc(test_pac)) == 123);
        CHECK(run(pc(test_pac_hints)) == 1);
        CHECK(run(pc(test_xpaclri)) == 1);
        CHECK(run(pc(test_syscall), 172) == uint64_t(getpid()));
        CHECK(run(pc(test_syscall), 178) > 0);
        CHECK(run(pc(test_syscall), 100000) == uint64_t(-38));
    }
    CHECK(jit.stats().syscalls == 6 && jit.stats().unsupported_syscalls == 2);
    const auto token = jit.add_import([](Registers& r, std::string&) {
        r.x[0] = 99;
        return true;
    });
    CHECK(run(pc(test_indirect), token) == 99);
    CHECK(run(token) == 99); // imported callback, e.g. a pthread key destructor
    auto reject = [&](uintptr_t at, uintptr_t arg = 0) {
        Arguments args;
        args.x[0] = arg;
        CHECK(!jit.invoke(at, args, nullptr, err) && !err.empty());
    };
    reject(base + 2);
    reject(base + size);
    CHECK(run(pc(test_platform)) == 534);
    reject(pc(test_trap));
    reject(pc(test_indirect), start); // arbitrary host destination

    uint64_t word = 0;
    for (int i = 1; i <= 50; ++i)
        CHECK(run(pc(test_exclusive), uintptr_t(&word)) == unsigned(i));
    CHECK(word == 50);
    uint64_t pair[2] = {1, 2};
    CHECK(run(pc(test_pair), uintptr_t(pair+2)) == 123);
    CHECK(pair[0] == 0 && pair[1] == 123);

    const auto tls = run(pc(test_tls));
    CHECK(tls && tls == run(pc(test_tls)));
    std::vector<std::thread> threads;
    std::atomic<bool> go = false;
    for (int i = 0; i < 6; ++i) {
        threads.emplace_back([&, i] {
            while (!go.load()) std::this_thread::yield();
            CHECK(run(pc(test_tls)) != tls);
            for (int j = 0; j < 1000; ++j) {
                uint64_t n = uint64_t(1 + i * 1000 + j);
                CHECK(run(base, n) == test_loop(n));
            }
        });
    }
    go = true;
    for (auto& thread : threads) thread.join();

    for (uint64_t n : {1, 1000, 100000}) {
        auto expected = test_loop(n);
        CHECK(run(base, n) == expected);
        auto before = jit.stats();
        unsigned repeats = unsigned(std::min<uint64_t>(10000, 1000000 / n));
        double host = median_ns([&] { CHECK(test_loop(n) == expected); }, repeats);
        double rewritten = median_ns([&] { CHECK(run(base, n) == expected); }, repeats);
        auto after = jit.stats();
        CHECK(after.linked > 0 && after.linked == before.linked);
        CHECK(after.blocks == before.blocks && after.used_bytes == before.used_bytes);
        std::printf("iterations=%llu native_ns=%.1f rewritten_ns=%.1f ratio=%.3f blocks=%llu "
                    "linked=%llu bytes=%llu\n", n, host, rewritten, rewritten/host,
                    after.blocks, after.linked, after.used_bytes);
    }

    // --- Phase 2A: Raw Linux AArch64 syscalls parity ---
    {
        uint32_t value = 1;
        timespec expired{};
        uint64_t args[] = {uintptr_t(&value), 9 | 128, 1, uintptr_t(&expired), 0, 0};
        CHECK(jit.linux_syscall(98, args) == -EINVAL); // no bits selected
        args[5] = 2;
        CHECK(jit.linux_syscall(98, args) == -110);
        args[1] |= 256; // absolute CLOCK_REALTIME
        CHECK(jit.linux_syscall(98, args) == -110);
        args[2] = 0;
        CHECK(jit.linux_syscall(98, args) == -11);
        timespec deadline{};
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += 2;
        std::atomic<int64_t> result{-1};
        std::thread waiter([&] {
            uint64_t wait[] = {uintptr_t(&value), 9 | 128, 1, uintptr_t(&deadline), 0, 2};
            result = jit.linux_syscall(98, wait);
        });
        uint64_t wake[] = {uintptr_t(&value), 10 | 128, 1, 0, 0, 2};
        int64_t unrelated = 0, matched = 0;
        for (int i = 0; i < 500 && !matched; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            wake[5] = 1;
            unrelated += jit.linux_syscall(98, wake);
            wake[5] = 2;
            matched = jit.linux_syscall(98, wake);
        }
        waiter.join();
        CHECK(unrelated == 0 && matched == 1 && result == 0);
    }
    {
        uint64_t a_facc[4] = {uint64_t(-100), reinterpret_cast<uintptr_t>("/"), 0, 0xdeadbeefULL};
        CHECK(jit.linux_syscall(48, a_facc) == 0);
        uint64_t a_miss[4] = {uint64_t(-100), reinterpret_cast<uintptr_t>("/no_such_artlet_file"), 0, 0};
        CHECK(jit.linux_syscall(48, a_miss) == -2); // -ENOENT
        char uts[6 * 65]{};
        uint64_t a_uname[1] = {reinterpret_cast<uintptr_t>(uts)};
        CHECK(jit.linux_syscall(160, a_uname) == 0 && uts[0] != '\0');
        int64_t tv[2] = {-1, -1};
        uint64_t a_gtod[2] = {reinterpret_cast<uintptr_t>(tv), 0};
        CHECK(jit.linux_syscall(169, a_gtod) == 0 && tv[0] > 0 && tv[1] >= 0 && tv[1] < 1000000);
        timespec ts{};
        uint64_t a_clk[2] = {1, reinterpret_cast<uintptr_t>(&ts)}; // CLOCK_MONOTONIC
        CHECK(jit.linux_syscall(113, a_clk) == 0 && (ts.tv_sec > 0 || ts.tv_nsec > 0));
        CHECK(jit.linux_syscall(173) == 1);  // Synthetic parent, even with no argument array.
        uint64_t self[] = {0};
        CHECK(jit.linux_syscall(155, self) == 1);
        CHECK(jit.linux_syscall(156, self) == 1);
        CHECK(jit.linux_syscall(214) == -12); // brk -> -ENOMEM
        int64_t ep = jit.linux_syscall(20, a_facc); // epoll_create1
        CHECK(ep >= 0);
        uint64_t a_close[1] = {static_cast<uint64_t>(ep)};
        CHECK(jit.linux_syscall(57, a_close) == 0);
    }

    // --- Phase 2B: bionic imports, POSIX socket TCP loopback and DNS ---
    {
        Imports net_imports;
        add_bionic_imports(jit, net_imports);
        install_platform(jit, net_imports);
        install_io(jit, net_imports);
        install_net(jit, net_imports);
        auto call_imp = [&](const char* name, std::initializer_list<uint64_t> il) -> int64_t {
            Arguments a{};
            size_t i = 0;
            for (uint64_t v : il) a.x[i++] = v;
            Result res{};
            std::string e;
            CHECK(jit.invoke(net_imports.at(name), a, &res, e));
            return static_cast<int64_t>(res.x0);
        };

        // eventfd helpers and ordinary I/O must share both the 64-bit count and
        // readiness. A successful write to the wrong socket endpoint never wakes poll.
        constexpr uint64_t nonblock = 0x800, semaphore = 1;
        {
            const auto event = call_imp("eventfd", {0, nonblock});
            CHECK(event >= 0);
            const auto efd = static_cast<uint64_t>(event);
            pollfd pfd{static_cast<int>(efd), POLLIN, 0};
            auto ready = [&] { return call_imp("poll", {reinterpret_cast<uint64_t>(&pfd), 1, 0}); };
            uint64_t count = 0;
            const auto ptr = reinterpret_cast<uint64_t>(&count);
            CHECK(call_imp("eventfd_write", {efd, 2}) == 0);
            CHECK(ready() == 1 && pfd.revents == POLLIN);
            CHECK(call_imp("eventfd_write", {efd, 3}) == 0);
            CHECK(call_imp("read", {efd, ptr, 8}) == 8 && count == 5 && ready() == 0);
            CHECK(call_imp("write", {efd, ptr, 8}) == 8 && ready() == 1);
            count = 0;
            CHECK(call_imp("eventfd_read", {efd, ptr}) == 0 && count == 5 && ready() == 0);
            CHECK(call_imp("eventfd_read", {efd, ptr}) == -1 && guest_errno == 11);
            CHECK(call_imp("eventfd_write", {efd, UINT64_MAX}) == -1 && guest_errno == 22);
            CHECK(call_imp("close", {efd}) == 0);
        }
        {
            const auto event = call_imp("eventfd", {2, semaphore | nonblock});
            CHECK(event >= 0);
            const auto efd = static_cast<uint64_t>(event);
            uint64_t count = 0;
            const auto ptr = reinterpret_cast<uint64_t>(&count);
            CHECK(call_imp("eventfd_read", {efd, ptr}) == 0 && count == 1);
            const uint64_t args[] = {efd, ptr, 8};
            CHECK(jit.linux_syscall(63, args) == 8 && count == 1);
            CHECK(jit.linux_syscall(63, args) == -11);
            CHECK(call_imp("close", {efd}) == 0);
        }

        CHECK(call_imp("closedir", {0}) == -1 && guest_errno == 22);

        FILE* temp = std::tmpfile();
        CHECK(temp);
        const uint64_t fd = fileno(temp);
        CHECK(write(fd, "abc", 3) == 3);
        CHECK(call_imp("fallocate64", {fd, 0, 4096, 4096}) == 0);
        CHECK(call_imp("fallocate", {fd, 0, 0, 32}) == 0);
        CHECK(call_imp("fallocate", {fd, 1, 8192, 4096}) == 0);
        struct stat st{};
        CHECK(fstat(fd, &st) == 0 && st.st_size == 8192 && lseek(fd, 0, SEEK_CUR) == 3);
        char bytes[4]{};
        CHECK(pread(fd, bytes, 4, 0) == 4 && !memcmp(bytes, "abc\0", 4));
        CHECK(call_imp("fallocate64", {fd, 0, 0, 0}) == -1 && guest_errno == 22);
        CHECK(call_imp("fallocate64", {fd, 0, INT64_MAX, 1}) == -1 && guest_errno == 27);
        CHECK(call_imp("fallocate64", {fd, 2, 0, 4096}) == -1 && guest_errno == 95);
        uint64_t allocation[]{fd, 0, 8192, 4096};
        CHECK(jit.linux_syscall(47, allocation) == 0 && guest_errno == 95);
        CHECK(fstat(fd, &st) == 0 && st.st_size == 12288);
        allocation[2] = UINT64_MAX;
        CHECK(jit.linux_syscall(47, allocation) == -22 && guest_errno == 95);
        std::fclose(temp);

        regex_t regex{};
        regmatch_t match{};
        const auto re = reinterpret_cast<uintptr_t>(&regex);
        CHECK(call_imp("regcomp", {re, uintptr_t("[a-z]+"), 1}) == 0);
        CHECK(call_imp("regexec", {re, uintptr_t("123abc"), 1, uintptr_t(&match), 0}) == 0);
        CHECK(match.rm_so == 3 && match.rm_eo == 6);
        CHECK(call_imp("regexec", {re, uintptr_t("123"), 0, 0, 0}) == 1);
        CHECK(call_imp("regerror", {1, re, 0, 0}) > 1);
        call_imp("regfree", {re});

        // Android nice -1 is a successful libc result, represented by 21 in the raw syscall.
        const uint64_t tid = call_imp("gettid", {});
        uint64_t priority[] = {0, tid, 11};
        CHECK(jit.linux_syscall(140, priority) == 0);
        CHECK(call_imp("getpriority", {0, 0}) == 11);
        CHECK(call_imp("setpriority", {0, tid, uint64_t(-1)}) == 0);
        guest_errno = 0;
        CHECK(call_imp("getpriority", {0, tid}) == -1 && guest_errno == 0);
        CHECK(jit.linux_syscall(141, priority) == 21);
        CHECK(call_imp("setpriority", {0, 0, uint64_t(-20)}) == 0);
        CHECK(call_imp("setpriority", {0, 1, 3}) == -1 && guest_errno == 1);
        CHECK(call_imp("getpriority", {0, uint64_t(-1)}) == -1 && guest_errno == 3);
        CHECK(call_imp("getpriority", {99, 0}) == -1 && guest_errno == 22);
        CHECK(jit.linux_syscall(141, priority) == 40 && guest_errno == 22);
        CHECK(call_imp("setpriority", {0, 0, 0}) == 0);
        CHECK(jit.linux_syscall(141, priority) == 20);

        // IPv6 inet_pton / inet_ntop with Linux AF_INET6 = 10
        uint8_t v6[16]{};
        CHECK(call_imp("inet_pton", {10, reinterpret_cast<uintptr_t>("::1"),
                                     reinterpret_cast<uintptr_t>(v6)}) == 1);
        CHECK(v6[15] == 1);
        char v6_str[64]{};
        CHECK(call_imp("inet_ntop", {10, reinterpret_cast<uintptr_t>(v6),
                                     reinterpret_cast<uintptr_t>(v6_str), sizeof(v6_str)}) != 0);
        CHECK(std::strcmp(v6_str, "::1") == 0);

        // getaddrinfo / freeaddrinfo on numeric loopback
        struct BionicAi {
            int32_t flags, family, socktype, protocol;
            uint32_t addrlen, pad;
            char* canonname;
            uint8_t* addr;
            BionicAi* next;
        };
        BionicAi hints{};
        hints.flags = 4; // AI_NUMERICHOST
        hints.family = 2; // AF_INET
        hints.socktype = 1; // SOCK_STREAM
        BionicAi* ai_res = nullptr;
        CHECK(call_imp("getaddrinfo", {reinterpret_cast<uintptr_t>("127.0.0.1"),
                                       reinterpret_cast<uintptr_t>("80"),
                                       reinterpret_cast<uintptr_t>(&hints),
                                       reinterpret_cast<uintptr_t>(&ai_res)}) == 0);
        CHECK(ai_res && ai_res->family == 2 && ai_res->addrlen == 16 && ai_res->addr);
        uint16_t ai_fam = 0;
        std::memcpy(&ai_fam, ai_res->addr, 2);
        CHECK(ai_fam == 2);
        call_imp("freeaddrinfo", {reinterpret_cast<uintptr_t>(ai_res)});

        // TCP loopback round-trip using Linux sockaddr_in + SOL_SOCKET=1/SO_REUSEADDR=2
        int srv = static_cast<int>(call_imp("socket", {2, 1 | 0x80000, 0})); // AF_INET, SOCK_STREAM|CLOEXEC
        CHECK(srv >= 0);
        int one = 1;
        CHECK(call_imp("setsockopt", {uint64_t(srv), 1, 2, reinterpret_cast<uintptr_t>(&one), sizeof(one)}) == 0);
        struct LinuxSockAddrIn { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; };
        LinuxSockAddrIn addr{2, 0, htonl(INADDR_LOOPBACK), {}};
        CHECK(call_imp("bind", {uint64_t(srv), reinterpret_cast<uintptr_t>(&addr), sizeof(addr)}) == 0);
        uint32_t alen = sizeof(addr);
        CHECK(call_imp("getsockname", {uint64_t(srv), reinterpret_cast<uintptr_t>(&addr),
                                       reinterpret_cast<uintptr_t>(&alen)}) == 0);
        CHECK(addr.family == 2 && ntohs(addr.port) > 0);
        CHECK(call_imp("listen", {uint64_t(srv), 4}) == 0);

        int cli = static_cast<int>(call_imp("socket", {2, 1 | 0x80000, 0}));
        CHECK(cli >= 0);
        CHECK(call_imp("connect", {uint64_t(cli), reinterpret_cast<uintptr_t>(&addr), sizeof(addr)}) == 0);
        LinuxSockAddrIn peer{};
        uint32_t plen = sizeof(peer);
        int acc = static_cast<int>(call_imp("accept", {uint64_t(srv), reinterpret_cast<uintptr_t>(&peer),
                                                       reinterpret_cast<uintptr_t>(&plen)}));
        CHECK(acc >= 0 && peer.family == 2);
        const char msg[] = "artlet-mac-net";
        CHECK(call_imp("send", {uint64_t(cli), reinterpret_cast<uintptr_t>(msg), sizeof(msg), 0x4000}) ==
              static_cast<int64_t>(sizeof(msg)));
        char buf[32]{};
        CHECK(call_imp("recv", {uint64_t(acc), reinterpret_cast<uintptr_t>(buf), sizeof(buf), 0}) ==
              static_cast<int64_t>(sizeof(msg)));
        CHECK(std::strcmp(buf, msg) == 0);
        close(acc);
        close(cli);
        close(srv);
    }

    // --- Phase 2C: Dynamic ELF TLS (TLSDESC) & @CriticalNative ---
    {
        const uint64_t init_vals[2] = {0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
        const uint64_t mod_id = GuestTlsRegistry::instance().register_module(
            init_vals, sizeof(init_vals), sizeof(init_vals) + 16, 16);
        CHECK(mod_id > 0);
        struct DescArg { uint64_t mod; uint64_t off; } darg{mod_id, 8};
        const uintptr_t tlsdesc_tok = jit.add_import([](Registers& r, std::string&) {
            const auto* slot = reinterpret_cast<const uint64_t*>(r.x[0]);
            const auto* a = reinterpret_cast<const DescArg*>(slot[1]);
            void* p = GuestTlsRegistry::instance().get_tls_addr(a->mod, a->off);
            r.x[0] = reinterpret_cast<uintptr_t>(p) - Rewriter::thread_pointer();
            return true;
        });
        uint64_t desc_slot[2] = {tlsdesc_tok, reinterpret_cast<uintptr_t>(&darg)};
        Arguments ta{};
        ta.x[0] = reinterpret_cast<uintptr_t>(desc_slot);
        ta.x[1] = desc_slot[0];
        Result tres{};
        CHECK(jit.invoke(pc(test_tlsdesc_call), ta, &tres, err));
        auto* main_tls_ptr = reinterpret_cast<uint64_t*>(tres.x0);
        CHECK(main_tls_ptr && *main_tls_ptr == init_vals[1]);
        *main_tls_ptr = 0x42424242ULL;

        std::thread worker([&] {
            Result wres{};
            std::string werr;
            CHECK(jit.invoke(pc(test_tlsdesc_call), ta, &wres, werr));
            auto* wptr = reinterpret_cast<uint64_t*>(wres.x0);
            CHECK(wptr && wptr != main_tls_ptr && *wptr == init_vals[1]);
        });
        worker.join();
        CHECK(*main_tls_ptr == 0x42424242ULL);

        Jni jni(jit);
        void* fn_ptr = jni.entry(pc(test_critical_sum10), "IIIIIIIIIII", err, /*critical=*/true);
        CHECK(fn_ptr != nullptr);
        using Sum10Fn = int (*)(int, int, int, int, int, int, int, int, int, int);
        auto sum10 = reinterpret_cast<Sum10Fn>(fn_ptr);
        CHECK(sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 55);
    }
    std::printf("[PASS] artlet_rewriter_tests (raw syscalls + sockets/DNS + TLSDESC + CriticalNative)\n");
}
