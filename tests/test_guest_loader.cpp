#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "guest/abi/guest_tls.hpp"
#include "guest/elf/apk_elf_source.hpp"
#include "guest/elf/elf_android_packed.hpp"
#include "guest/elf/elf_format.hpp"
#include "guest/guest_abi.hpp"
#include "guest/guest_loader.hpp"
#include "guest/guest_module.hpp"
#include "guest/native_bridge_handles.hpp"
#include "guest/ndk/vulkan_dispatch.hpp"
#include "platform/guest_memory.hpp"
#include "platform/pal.hpp"

#define CHECK(expr)                                                                     \
    do {                                                                                \
        if (!(expr)) {                                                                  \
            std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            return 1;                                                                   \
        }                                                                               \
    } while (0)

namespace {

void append_sleb128(std::vector<uint8_t>* out, int64_t val) {
    bool more = true;
    while (more) {
        uint8_t byte = static_cast<uint8_t>(val & 0x7F);
        val >>= 7;
        bool sign_bit = (byte & 0x40) != 0;
        if ((val == 0 && !sign_bit) || (val == -1 && sign_bit)) {
            more = false;
        } else {
            byte |= 0x80;
        }
        out->push_back(byte);
    }
}

}  // namespace

#if defined(__x86_64__)
extern "C" int artlet_test_call_poll_poisoned_nfds(void* fn,
                                                   struct pollfd* fds,
                                                   uint64_t poisoned_nfds,
                                                   int timeout);
asm(".text\n"
    ".globl artlet_test_call_poll_poisoned_nfds\n"
    ".type artlet_test_call_poll_poisoned_nfds, @function\n"
    "artlet_test_call_poll_poisoned_nfds:\n"
    "  movq %rdi, %rax\n"
    "  movq %rsi, %rdi\n"
    "  movq %rdx, %rsi\n"
    "  movl %ecx, %edx\n"
    "  jmp *%rax\n"
    ".size artlet_test_call_poll_poisoned_nfds, .-artlet_test_call_poll_poisoned_nfds\n");
#endif

int main(int argc, char** argv) {
    using namespace artlet;

    if (argc == 2 && !std::strcmp(argv[1], "--no-vulkan-driver")) {
        namespace vk = guest::vk;
        CHECK(!gfx::probed_vulkan_capabilities());
        uint32_t version = VK_API_VERSION_1_0;
        CHECK(vk::vkEnumerateInstanceVersion(&version) == VK_ERROR_INCOMPATIBLE_DRIVER);
        CHECK(version == 0);
        const auto* caps = gfx::probed_vulkan_capabilities();
        CHECK(caps && caps->hardware_level < 0 && caps->reason[0]);
        CHECK(!vk::vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
        uint32_t count = 123;
        CHECK(vk::vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) ==
              VK_ERROR_INCOMPATIBLE_DRIVER);
        CHECK(count == 0);
        VkInstanceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        VkInstance instance{};
        CHECK(vk::vkCreateInstance(&info, nullptr, &instance) == VK_ERROR_INCOMPATIBLE_DRIVER);
        CHECK(!instance && &gfx::vulkan_capabilities() == caps);
        return 0;
    }

    // 1. Verify PAL GuestMemoryRegion honors dynamic page size & rejects W^X.
    {
        pal::GuestMemoryRegion reg;
        std::string err;
        const size_t ps = pal::page_size();
        CHECK(ps >= 4096 && (ps & (ps - 1)) == 0);
        CHECK(pal::GuestMemoryRegion::reserve(ps * 4, 16384, &reg, &err));
        CHECK(reg.valid());
        CHECK((reinterpret_cast<uintptr_t>(reg.base()) % 16384) == 0);
        CHECK(reg.make_writable(0, ps, &err));
        reg.base()[0] = 0x42;
        CHECK(reg.protect(0, ps, pal::MemProt::Read, &err));
        CHECK(reg.base()[0] == 0x42);

        std::string wx_err;
        CHECK(!reg.protect(0, ps, pal::MemProt::Read | pal::MemProt::Write | pal::MemProt::Exec, &wx_err));
        CHECK(wx_err.find("W^X") != std::string::npos);
        reg.release();
        CHECK(!reg.valid());
    }

    // 2. Verify ELF GNU / SysV hash functions & APK entry splitter.
    {
        CHECK(guest::elf_gnu_hash("JNI_OnLoad") != 0);
        CHECK(guest::elf_sysv_hash("JNI_OnLoad") != 0);

        std::string apk, entry;
        CHECK(guest::elf::split_apk_entry_spec("/tmp/app.apk!/lib/x86_64/libfoo.so", &apk, &entry));
        CHECK(apk == "/tmp/app.apk");
        CHECK(entry == "lib/x86_64/libfoo.so");
        CHECK(!guest::elf::split_apk_entry_spec("/tmp/libfoo.so", &apk, &entry));
    }

    // 3. Verify explicit GuestAbi table rejects unknown symbols & translates Bionic sysconf/pathconf.
    {
        auto& abi = guest::GuestAbi::instance();
        guest::GuestAbiConfig cfg;
        cfg.logical_uid = 10042;
        cfg.android_api_level = 37;
        abi.configure(cfg);

        CHECK(abi.is_virtual_system_library("libc.so"));
        CHECK(abi.is_virtual_system_library("libdl.so"));
        CHECK(abi.is_virtual_system_library("liblog.so"));
        CHECK(abi.is_virtual_system_library("libandroid.so"));
        CHECK(abi.is_virtual_system_library("libjnigraphics.so"));
        auto z = abi.virtual_library_handle("libz.so");
        CHECK(z && abi.is_virtual_library_handle(z));
        for (auto name : {"gzopen", "gzopen64", "inflateBack", "gzprintf", "crc32"}) {
            auto fn = abi.resolve_symbol_in_virtual_library(z, name);
            CHECK(fn && fn == abi.resolve_symbol(name));
        }
        CHECK(!abi.resolve_symbol_in_virtual_library(z, "open"));
        CHECK(!abi.resolve_symbol_in_virtual_library(z, "malloc"));
        CHECK(!abi.is_virtual_system_library("libm21a_main.so"));

        CHECK(abi.resolve_symbol("__errno") != nullptr);
        CHECK(abi.resolve_symbol("__cxa_atexit") != nullptr);
        CHECK(abi.resolve_symbol("__tls_get_addr") != nullptr);
        CHECK(abi.resolve_symbol("__cxa_thread_atexit_impl") != nullptr);
        CHECK(abi.resolve_symbol("ASharedMemory_create") != nullptr);
        CHECK(abi.resolve_symbol("AndroidBitmap_lockPixels") != nullptr);
        // No Runtime Pack was configured in this test. Never substitute
        // a fake asset handle or expose a partial set of resource APIs.
        CHECK(abi.resolve_symbol("AAssetManager_fromJava") == nullptr);
        CHECK(abi.resolve_symbol("AConfiguration_new") == nullptr);
        CHECK(abi.resolve_symbol("definitely_nonexistent_host_symbol_xyz") == nullptr);
        // Must NOT leak host C++ runtime symbols into Guest namespace.
        CHECK(abi.resolve_symbol("__gxx_personality_v0") == nullptr);
        CHECK(abi.resolve_symbol("_Unwind_RaiseException") == nullptr);

        // Verify Bionic sysconf constants (39 = _SC_PAGESIZE, 97 = _SC_NPROCESSORS_ONLN).
        using SysconfFn = long (*)(int);
        auto b_sysconf = reinterpret_cast<SysconfFn>(abi.resolve_symbol("sysconf"));
        CHECK(b_sysconf != nullptr);
        CHECK(b_sysconf(39) == static_cast<long>(pal::page_size()));
        CHECK(b_sysconf(40) == static_cast<long>(pal::page_size()));
        CHECK(b_sysconf(97) >= 1);

        // Verify Bionic pathconf constant (5 = _PC_PATH_MAX).
        using PathconfFn = long (*)(const char*, int);
        auto b_pathconf = reinterpret_cast<PathconfFn>(abi.resolve_symbol("pathconf"));
        CHECK(b_pathconf != nullptr);
        CHECK(b_pathconf("/", 5) >= 256);

        // Verify Bionic 8-byte sigset helpers never overwrite past 8 bytes.
        using SigEmptyFn = int (*)(uint64_t*);
        using SigAddFn = int (*)(uint64_t*, int);
        using SigIsMemFn = int (*)(const uint64_t*, int);
        auto b_sigempty = reinterpret_cast<SigEmptyFn>(abi.resolve_symbol("sigemptyset"));
        auto b_sigadd = reinterpret_cast<SigAddFn>(abi.resolve_symbol("sigaddset"));
        auto b_sigismem = reinterpret_cast<SigIsMemFn>(abi.resolve_symbol("sigismember"));
        uint64_t guard[2] = {0xFFFFFFFFFFFFFFFFull, 0xCAFEBABE12345678ull};
        CHECK(b_sigempty(&guard[0]) == 0);
        CHECK(guard[0] == 0 && guard[1] == 0xCAFEBABE12345678ull);
        CHECK(b_sigadd(&guard[0], 12) == 0);
        CHECK(b_sigismem(&guard[0], 12) == 1);
        CHECK(b_sigismem(&guard[0], 11) == 0);
        CHECK(guard[1] == 0xCAFEBABE12345678ull);
    }

    // 4. Verify Guest __cxa_atexit runs in strict inverse order per dso_handle.
    {
        auto& abi = guest::GuestAbi::instance();
        using AtExitFn = int (*)(void (*)(void*), void*, void*);
        auto reg_fn = reinterpret_cast<AtExitFn>(abi.resolve_symbol("__cxa_atexit"));
        CHECK(reg_fn != nullptr);

        static std::vector<int> order;
        order.clear();
        auto cb = [](void* p) { order.push_back(static_cast<int>(reinterpret_cast<intptr_t>(p))); };
        int dso_a = 0, dso_b = 0;
        reg_fn(cb, reinterpret_cast<void*>(1), &dso_a);
        reg_fn(cb, reinterpret_cast<void*>(2), &dso_b);
        reg_fn(cb, reinterpret_cast<void*>(3), &dso_a);
        abi.run_cxa_finalize(&dso_a);
        CHECK(order.size() == 2 && order[0] == 3 && order[1] == 1);
        abi.run_cxa_finalize(&dso_b);
        CHECK(order.size() == 3 && order[2] == 2);
    }

    // 5. Verify Android APS2 packed relocation decoder (valid + corrupt rejection).
    {
        std::vector<uint8_t> aps2 = {'A', 'P', 'S', '2'};
        append_sleb128(&aps2, 3);      // num_relocs = 3
        append_sleb128(&aps2, 0x1000); // initial r_offset = 0x1000
        // Group 1: 2 relocs, grouped by info (1) + offset delta (2) + has addend (8) = 11
        append_sleb128(&aps2, 2);
        append_sleb128(&aps2, 1 | 2 | 8);
        append_sleb128(&aps2, 8);      // offset delta = +8
        append_sleb128(&aps2, guest::elf::kRX86_64Relative);
        append_sleb128(&aps2, 0x2000); // addend[0] = 0x2000
        append_sleb128(&aps2, 0x10);   // addend[1] = 0x2010
        // Group 2: 1 reloc, grouped by info (1), no addend
        append_sleb128(&aps2, 1);
        append_sleb128(&aps2, 1);
        append_sleb128(&aps2, (5ll << 32) | guest::elf::kRX86_64GlobDat);
        append_sleb128(&aps2, 0x100);  // offset = 0x1010 + 0x100 = 0x1110

        std::vector<guest::elf::Elf64Rela> relas;
        std::string err;
        CHECK(guest::elf::decode_android_packed_rela(aps2.data(), aps2.size(), &relas, &err));
        CHECK(relas.size() == 3);
        CHECK(relas[0].r_offset == 0x1008 && relas[0].r_info == guest::elf::kRX86_64Relative &&
              relas[0].r_addend == 0x2000);
        CHECK(relas[1].r_offset == 0x1010 && relas[1].r_info == guest::elf::kRX86_64Relative &&
              relas[1].r_addend == 0x2010);
        CHECK(relas[2].r_offset == 0x1110 &&
              guest::elf::rela_sym(relas[2].r_info) == 5 &&
              guest::elf::rela_type(relas[2].r_info) == guest::elf::kRX86_64GlobDat &&
              relas[2].r_addend == 0);

        // Bad magic & truncated stream must fail cleanly.
        std::vector<uint8_t> bad_magic = {'B', 'A', 'D', '!'};
        CHECK(!guest::elf::decode_android_packed_rela(bad_magic.data(), bad_magic.size(), &relas, &err));
        CHECK(!guest::elf::decode_android_packed_rela(aps2.data(), 6, &relas, &err));
    }

    // 6. Verify Dynamic ELF TLS registry isolation across threads & LIFO thread-exit dtors.
    {
        uint64_t init_data[2] = {0x1122334455667788ull, 0xAABBCCDDEEFF0011ull};
        uint64_t mod_id = guest::GuestTlsRegistry::instance().register_module(
            init_data, sizeof(init_data), 32, 16);
        CHECK(mod_id > 0);

        guest::GuestTlsIndex idx0{mod_id, 0};
        guest::GuestTlsIndex idx2{mod_id, 16};
        auto* main_p0 = static_cast<uint64_t*>(guest::bionic_tls_get_addr(&idx0));
        auto* main_p2 = static_cast<uint64_t*>(guest::bionic_tls_get_addr(&idx2));
        CHECK(main_p0 != nullptr && *main_p0 == 0x1122334455667788ull);
        CHECK(main_p2 != nullptr && *main_p2 == 0ull);  // BSS zero-initialized
        *main_p0 = 0xDEADBEEFull;

        static std::vector<int> dtor_order;
        dtor_order.clear();
        std::atomic<bool> thread_ok{false};
        std::thread worker([&]() {
            auto* wp0 = static_cast<uint64_t*>(guest::bionic_tls_get_addr(&idx0));
            if (wp0 && *wp0 == 0x1122334455667788ull && wp0 != main_p0) {
                *wp0 = 0x42424242ull;
                auto dtor = [](void* p) {
                    dtor_order.push_back(static_cast<int>(reinterpret_cast<intptr_t>(p)));
                };
                guest::bionic_cxa_thread_atexit_impl(dtor, reinterpret_cast<void*>(10), nullptr);
                guest::bionic_cxa_thread_atexit_impl(dtor, reinterpret_cast<void*>(20), nullptr);
                thread_ok.store(true);
            }
        });
        worker.join();
        CHECK(thread_ok.load());
        CHECK(*main_p0 == 0xDEADBEEFull);  // Main thread untouched
        CHECK(dtor_order.size() == 2 && dtor_order[0] == 20 && dtor_order[1] == 10);
    }

    // 7. Verify ASharedMemory_create / getSize / setProt(PROT_READ) sealing semantics.
    {
        auto& abi = guest::GuestAbi::instance();
        using CreateFn = int (*)(const char*, size_t);
        using GetSizeFn = size_t (*)(int);
        using SetProtFn = int (*)(int, int);
        auto fn_create = reinterpret_cast<CreateFn>(abi.resolve_symbol("ASharedMemory_create"));
        auto fn_size = reinterpret_cast<GetSizeFn>(abi.resolve_symbol("ASharedMemory_getSize"));
        auto fn_prot = reinterpret_cast<SetProtFn>(abi.resolve_symbol("ASharedMemory_setProt"));
        CHECK(fn_create && fn_size && fn_prot);

        int fd = fn_create("unit-test-shm", 4096);
        CHECK(fd >= 0);
        CHECK(fn_size(fd) == 4096);

        void* rw = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(rw != MAP_FAILED);
        std::memcpy(rw, "ARTLET_SHM", 12);
        ::munmap(rw, 4096);

        CHECK(fn_prot(fd, PROT_READ) == 0);
        void* denied = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(denied == MAP_FAILED && errno == EPERM);

        void* ro = ::mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0);
        CHECK(ro != MAP_FAILED);
        CHECK(std::memcmp(ro, "ARTLET_SHM", 12) == 0);
        ::munmap(ro, 4096);
        ::close(fd);
    }

    // 8. Opaque ART handles are independent from Guest libdl and host handles.
    {
        guest::NativeBridgeHandles handles;
        auto a = std::make_shared<guest::GuestModule>();
        auto b = std::make_shared<guest::GuestModule>();
        void* first = handles.open(a);
        void* second = handles.open(b);
        CHECK(first && second && first != second);
        CHECK(!handles.owns(a.get()) && !handles.owns(RTLD_DEFAULT));
        CHECK(!handles.lookup(RTLD_NEXT) && !handles.close(RTLD_NEXT));
        CHECK(handles.open(a) == first && handles.close(first));
        CHECK(handles.lookup(first) == a && handles.lookup(second) == b);
        CHECK(handles.close(first) && !handles.close(first));
        CHECK(handles.owns(first) && !handles.lookup(first));
        CHECK(handles.open(a) == first && handles.lookup(first) == a);
        CHECK(handles.close(first) && handles.close(second));
    }

    // 9. Verify ABI shims: crc32, Bionic addrinfo swap, setbuf(1024), Go reserved TLS slot.
    {
        auto& abi = guest::GuestAbi::instance();
        using Crc32Fn = unsigned long (*)(unsigned long, const unsigned char*, unsigned int);
        auto fn_crc = reinterpret_cast<Crc32Fn>(abi.resolve_symbol("crc32"));
        CHECK(fn_crc != nullptr);
        const unsigned char vec[] = "123456789";
        CHECK(fn_crc(0, vec, 9) == 0xCBF43926ul);

        // Verify Bionic struct addrinfo layout (ai_canonname at 24, ai_addr at 32).
        struct TestBionicAddrInfo {
            int32_t ai_flags;
            int32_t ai_family;
            int32_t ai_socktype;
            int32_t ai_protocol;
            uint32_t ai_addrlen;
            int32_t _pad;
            char* ai_canonname;
            void* ai_addr;
            TestBionicAddrInfo* ai_next;
        };
        using GetAddrInfoFn = int (*)(const char*, const char*, const TestBionicAddrInfo*, TestBionicAddrInfo**);
        using FreeAddrInfoFn = void (*)(TestBionicAddrInfo*);
        auto fn_gai = reinterpret_cast<GetAddrInfoFn>(abi.resolve_symbol("getaddrinfo"));
        auto fn_fai = reinterpret_cast<FreeAddrInfoFn>(abi.resolve_symbol("freeaddrinfo"));
        CHECK(fn_gai && fn_fai);

        TestBionicAddrInfo hints{};
        hints.ai_flags = 0x0004 | 0x0008;  // Bionic AI_NUMERICHOST | AI_NUMERICSERV
        hints.ai_family = 2;               // AF_INET
        hints.ai_socktype = 1;             // SOCK_STREAM
        TestBionicAddrInfo* res = nullptr;
        CHECK(fn_gai("127.0.0.1", "8080", &hints, &res) == 0);
        CHECK(res != nullptr && res->ai_addr != nullptr && res->ai_addrlen == 16);
        fn_fai(res);

        // Verify Bionic setbuf(1024) never overflows a 1024-byte stack buffer (glibc BUFSIZ=8192!).
        using SetBufFn = void (*)(FILE*, char*);
        auto fn_setbuf = reinterpret_cast<SetBufFn>(abi.resolve_symbol("setbuf"));
        CHECK(fn_setbuf != nullptr);
        struct GuardedBuf {
            uint64_t guard_lo;
            char buf[1024];
            uint64_t guard_hi;
        } gb{};
        gb.guard_lo = 0x1122334455667788ull;
        gb.guard_hi = 0x8877665544332211ull;
        FILE* tf = std::tmpfile();
        CHECK(tf != nullptr);
        fn_setbuf(tf, gb.buf);
        const char msg[] = "artlet-setbuf-1024-check";
        for (int i = 0; i < 100; ++i) {
            CHECK(std::fwrite(msg, 1, sizeof(msg) - 1, tf) == sizeof(msg) - 1);
        }
        CHECK(std::fflush(tf) == 0);
        std::fclose(tf);
        CHECK(gb.guard_lo == 0x1122334455667788ull && gb.guard_hi == 0x8877665544332211ull);

        // Verify Go reserved low-index (<32) glibc TLS slot validated with dual sentinels.
        auto& tls = guest::GuestTlsRegistry::instance();
        CHECK(tls.go_tls_is_ready());
        CHECK(static_cast<unsigned>(tls.go_tls_reserved_key()) < 32u);
        CHECK(tls.go_tls_verified_offset() >= 64u && tls.go_tls_verified_offset() < 3072u);

        // Verify narrow *_l ctype functions, strsignal, sys_signame data symbol, and __assert2 abort.
        using CtypeLFn = int (*)(int, locale_t);
        using NewLocaleFn = locale_t (*)(int, const char*, locale_t);
        using FreeLocaleFn = void (*)(locale_t);
        using StrSignalFn = char* (*)(int);
        using Assert2Fn = void (*)(const char*, int, const char*, const char*);
        auto fn_isdigit_l = reinterpret_cast<CtypeLFn>(abi.resolve_symbol("isdigit_l"));
        auto fn_islower_l = reinterpret_cast<CtypeLFn>(abi.resolve_symbol("islower_l"));
        auto fn_isupper_l = reinterpret_cast<CtypeLFn>(abi.resolve_symbol("isupper_l"));
        auto fn_isxdigit_l = reinterpret_cast<CtypeLFn>(abi.resolve_symbol("isxdigit_l"));
        auto fn_newlocale = reinterpret_cast<NewLocaleFn>(abi.resolve_symbol("newlocale"));
        auto fn_freelocale = reinterpret_cast<FreeLocaleFn>(abi.resolve_symbol("freelocale"));
        auto fn_strsignal = reinterpret_cast<StrSignalFn>(abi.resolve_symbol("strsignal"));
        auto fn_assert2 = reinterpret_cast<Assert2Fn>(abi.resolve_symbol("__assert2"));
        auto* signames = reinterpret_cast<const char* const*>(abi.resolve_symbol("sys_signame"));
        CHECK(fn_isdigit_l && fn_islower_l && fn_isupper_l && fn_isxdigit_l);
        CHECK(fn_newlocale && fn_freelocale && fn_strsignal && fn_assert2 && signames);

        locale_t loc = fn_newlocale(LC_ALL_MASK, "C", nullptr);
        CHECK(fn_isdigit_l('7', loc) != 0 && fn_isdigit_l('a', loc) == 0);
        CHECK(fn_islower_l('z', loc) != 0 && fn_islower_l('Z', loc) == 0);
        CHECK(fn_isupper_l('A', loc) != 0 && fn_isupper_l('a', loc) == 0);
        CHECK(fn_isxdigit_l('f', loc) != 0 && fn_isxdigit_l('g', loc) == 0);
        fn_freelocale(loc);

        const char* sigterm_str = fn_strsignal(SIGTERM);
        CHECK(sigterm_str != nullptr && std::strlen(sigterm_str) > 0);
        CHECK(signames[SIGSEGV] != nullptr && std::strcmp(signames[SIGSEGV], "SEGV") == 0);
        CHECK(signames[SIGTERM] != nullptr && std::strcmp(signames[SIGTERM], "TERM") == 0);

        // Verify __assert2 terminates the process with SIGABRT inside an isolated child process.
        std::fflush(nullptr);
        pid_t child = ::fork();
        CHECK(child >= 0);
        if (child == 0) {
            std::freopen("/dev/null", "w", stderr);
            fn_assert2("guest_test.c", 42, "test_fn", "1 == 2");
            ::_exit(0);
        }
        int status = 0;
        CHECK(::waitpid(child, &status, 0) == child);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }

    // 10. Verify Flutter/Dart Bionic ABI: 16B sem_t canary, 88B jmp_buf canary/nested/sigmask,
    //     32-bit poll nfds widening, __system_property_find/read_callback, __gnu_strerror_r.
    {
        auto& abi = guest::GuestAbi::instance();

        // 10a. Bionic 16-byte sem_t canary & cross-thread wakeup + timedwait timeout
        using SemInitFn = int (*)(void*, int, unsigned int);
        using SemDestroyFn = int (*)(void*);
        using SemWaitFn = int (*)(void*);
        using SemTryWaitFn = int (*)(void*);
        using SemTimedWaitFn = int (*)(void*, const struct timespec*);
        using SemPostFn = int (*)(void*);
        using SemGetValueFn = int (*)(void*, int*);
        auto fn_sem_init = reinterpret_cast<SemInitFn>(abi.resolve_symbol("sem_init"));
        auto fn_sem_destroy = reinterpret_cast<SemDestroyFn>(abi.resolve_symbol("sem_destroy"));
        auto fn_sem_wait = reinterpret_cast<SemWaitFn>(abi.resolve_symbol("sem_wait"));
        auto fn_sem_trywait = reinterpret_cast<SemTryWaitFn>(abi.resolve_symbol("sem_trywait"));
        auto fn_sem_timedwait = reinterpret_cast<SemTimedWaitFn>(abi.resolve_symbol("sem_timedwait"));
        auto fn_sem_post = reinterpret_cast<SemPostFn>(abi.resolve_symbol("sem_post"));
        auto fn_sem_getvalue = reinterpret_cast<SemGetValueFn>(abi.resolve_symbol("sem_getvalue"));
        CHECK(fn_sem_init && fn_sem_destroy && fn_sem_wait && fn_sem_trywait &&
              fn_sem_timedwait && fn_sem_post && fn_sem_getvalue);

        struct GuardedBionicSem {
            uint64_t lo = 0xCAFEBABE11223344ull;
            uint8_t sem[16]{};
            uint64_t hi = 0xDEADBEEF55667788ull;
        } gs;
        CHECK(fn_sem_init(gs.sem, 0, 0) == 0);
        CHECK(fn_sem_trywait(gs.sem) == -1 && errno == EAGAIN);
        int sval = -1;
        CHECK(fn_sem_getvalue(gs.sem, &sval) == 0 && sval == 0);

        struct timespec ts{};
        ::clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 5000000L;  // +5ms
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        CHECK(fn_sem_timedwait(gs.sem, &ts) == -1 && errno == ETIMEDOUT);

        std::atomic<int> wake_count{0};
        std::thread waiter([&]() {
            if (fn_sem_wait(gs.sem) == 0) {
                wake_count.fetch_add(1);
            }
        });
        ::usleep(10000);
        CHECK(fn_sem_post(gs.sem) == 0);
        waiter.join();
        CHECK(wake_count.load() == 1);
        CHECK(fn_sem_destroy(gs.sem) == 0);
        CHECK(gs.lo == 0xCAFEBABE11223344ull && gs.hi == 0xDEADBEEF55667788ull);

        // 10b. Bionic 88-byte jmp_buf canary, callee-saved regs, val==0 -> 1, nested jumps, sigmask
        using SetJmpFn = int (*)(void*);
        using SigSetJmpFn = int (*)(void*, int);
        using LongJmpFn = void (*)(void*, int);
        auto fn_setjmp = reinterpret_cast<SetJmpFn>(abi.resolve_symbol("setjmp"));
        auto fn_longjmp = reinterpret_cast<LongJmpFn>(abi.resolve_symbol("longjmp"));
        auto fn_usetjmp = reinterpret_cast<SetJmpFn>(abi.resolve_symbol("_setjmp"));
        auto fn_ulongjmp = reinterpret_cast<LongJmpFn>(abi.resolve_symbol("_longjmp"));
        auto fn_sigsetjmp = reinterpret_cast<SigSetJmpFn>(abi.resolve_symbol("sigsetjmp"));
        auto fn_siglongjmp = reinterpret_cast<LongJmpFn>(abi.resolve_symbol("siglongjmp"));
        CHECK(fn_setjmp && fn_longjmp && fn_usetjmp && fn_ulongjmp && fn_sigsetjmp && fn_siglongjmp);

        struct GuardedJmpBuf {
            uint64_t lo = 0x1111222233334444ull;
            uint8_t buf[88]{};
            uint64_t hi = 0x9999888877776666ull;
        } gj1, gj2;
        volatile uint64_t local_a = 0xABCDEF0123456789ull;
        volatile int stage = 0;

        int r1 = fn_setjmp(gj1.buf);
        if (r1 == 0) {
            stage = 1;
            int r2 = fn_usetjmp(gj2.buf);
            if (r2 == 0) {
                stage = 2;
                fn_ulongjmp(gj2.buf, 0);  // must return 1!
            }
            CHECK(r2 == 1);
            CHECK(stage == 2);
            fn_longjmp(gj1.buf, 42);
        }
        CHECK(r1 == 42);
        CHECK(local_a == 0xABCDEF0123456789ull);
        CHECK(gj1.lo == 0x1111222233334444ull && gj1.hi == 0x9999888877776666ull);
        CHECK(gj2.lo == 0x1111222233334444ull && gj2.hi == 0x9999888877776666ull);

        // Verify sigsetjmp(buf, 1) restores signal mask across siglongjmp.
        sigset_t usr1_mask;
        sigemptyset(&usr1_mask);
        sigaddset(&usr1_mask, SIGUSR1);
        ::pthread_sigmask(SIG_UNBLOCK, &usr1_mask, nullptr);
        GuardedJmpBuf gj3;
        int r3 = fn_sigsetjmp(gj3.buf, 1);
        if (r3 == 0) {
            ::pthread_sigmask(SIG_BLOCK, &usr1_mask, nullptr);
            fn_siglongjmp(gj3.buf, 7);
        }
        CHECK(r3 == 7);
        sigset_t after_mask;
        sigemptyset(&after_mask);
        ::pthread_sigmask(SIG_SETMASK, nullptr, &after_mask);
        CHECK(!sigismember(&after_mask, SIGUSR1));
        CHECK(gj3.lo == 0x1111222233334444ull && gj3.hi == 0x9999888877776666ull);

        // 10c. Bionic poll 32-bit nfds widening with upper-32-bit register garbage (inline asm shim, zero C++ UB)
        int pfd[2] = {-1, -1};
        CHECK(::pipe(pfd) == 0);
        const char byte = 'X';
        CHECK(::write(pfd[1], &byte, 1) == 1);
        struct pollfd fds[1] = {{pfd[0], POLLIN, 0}};
        void* fn_poll_addr = abi.resolve_symbol("poll");
        CHECK(fn_poll_addr != nullptr);
        const uint64_t poisoned_nfds = (0xDEADBEEFull << 32) | 1ull;
        int poll_rc = -1;
#if defined(__x86_64__)
        poll_rc = artlet_test_call_poll_poisoned_nfds(fn_poll_addr, fds, poisoned_nfds, 100);
#else
        using Poll32Fn = int (*)(struct pollfd*, uint32_t, int);
        poll_rc = reinterpret_cast<Poll32Fn>(fn_poll_addr)(fds, 1u, 100);
#endif
        CHECK(poll_rc == 1);
        CHECK((fds[0].revents & POLLIN) != 0);
        ::close(pfd[0]);
        ::close(pfd[1]);

        // 10d. __system_property_find + __system_property_read_callback + __gnu_strerror_r
        using PropFindFn = const void* (*)(const char*);
        using PropReadCbFn = void (*)(const void*, void (*)(void*, const char*, const char*, uint32_t), void*);
        using GnuStrErrFn = char* (*)(int, char*, size_t);
        auto fn_pfind = reinterpret_cast<PropFindFn>(abi.resolve_symbol("__system_property_find"));
        auto fn_prcb = reinterpret_cast<PropReadCbFn>(abi.resolve_symbol("__system_property_read_callback"));
        auto fn_gerr = reinterpret_cast<GnuStrErrFn>(abi.resolve_symbol("__gnu_strerror_r"));
        CHECK(fn_pfind && fn_prcb && fn_gerr);
        const void* pi = fn_pfind("ro.product.cpu.abi");
        CHECK(pi != nullptr);
        std::string got_abi;
        fn_prcb(pi, [](void* cookie, const char*, const char* val, uint32_t) {
            *static_cast<std::string*>(cookie) = val ? val : "";
        }, &got_abi);
        CHECK(got_abi == "x86_64");
        char ebuf[64]{};
        CHECK(fn_gerr(ENOENT, ebuf, sizeof(ebuf)) == ebuf && std::strlen(ebuf) > 0);
    }

    // 11. Verify corrupt/missing ELF specs are cleanly rejected.
    {
        guest::elf::ElfSourceBlob blob;
        std::string err;
        CHECK(!guest::elf::read_elf_source("/nonexistent/app.apk!/lib/x86_64/libx.so", &blob, &err));
        CHECK(!err.empty());
        CHECK(!guest::elf::probe_elf_supported("/nonexistent/libx.so"));
    }

    std::printf("artlet_guest_tests PASSED\n");
    return 0;
}
