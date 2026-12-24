#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/arm64_libc.hpp"
#include "guest/proc_maps.hpp"
#include "guest/abi/bionic_trace.hpp"
#include "guest/abi/bionic_walk.hpp"
#include "platform/resource_limits.hpp"
#include <sys/resource.h>

#include <fcntl.h>
#include <sys/mman.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#include <unistd.h>
#include "guest/abi/arm64_atexit.hpp"
#include "guest/abi/guest_tls.hpp"
#include "guest/abi/arm64_zlib.hpp"
#include "guest/libdl.hpp"

#include <unordered_map>
#include "guest/abi/bionic_ctype.hpp"
#include "guest/elf/aarch64_image.hpp"
#include "guest/elf/apk_elf_source.hpp"

#include <fstream>

#include <array>
#include <cstring>
#include <future>
#include <thread>

using namespace artlet::guest;

#define CHECK(x) do { if (!(x)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::abort(); \
} } while (0)

static void image_reads() {
    // Simulate a stored APK member with adjacent data on both sides.
    char path[] = "/tmp/artlet-elf-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    constexpr size_t member = 32 * 1024;
    std::vector<uint8_t> bytes(member + 32);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = i % 251;
    CHECK(write(fd, bytes.data(), bytes.size()) == ssize_t(bytes.size()));
    elf::ElfSourceBlob blob;
    blob.stream = std::make_shared<std::ifstream>(path, std::ios::binary);
    CHECK(*blob.stream && unlink(path) == 0);
    blob.data_offset = 16;
    blob.length = member;
    blob.bytes.assign(bytes.begin() + 16, bytes.begin() + 16 + 4096);
    uint8_t dst[16]{};
    for (size_t offset : {0u, 4090u, 16384u, 32752u}) {
        CHECK(blob.read_at(dst, offset, sizeof(dst)));
        CHECK(!std::memcmp(dst, bytes.data() + 16 + offset, sizeof(dst)));
    }
    CHECK(!blob.read_at(dst, member - 1, 2));
    CHECK(!blob.read_at(dst, SIZE_MAX, 2));
    CHECK(!ftruncate(fd, 16));
    CHECK(!blob.read_at(dst, 8192, sizeof(dst)));
    CHECK(!close(fd));

    elf::ElfSourceBlob snapshot;
    snapshot.bytes = {11, 22};
    CHECK(snapshot.read_at(dst, 1, 1) && dst[0] == 22);
    CHECK(!snapshot.read_at(dst, 1, 2));
}

static void large_load_alignment() {
    // 64K PT_LOAD alignment with a 4K RELRO boundary inside writable data.
    constexpr size_t split = 0x21000;
    elf::Elf64Ehdr eh{};
    eh.e_machine = elf::kEmAArch64;
    eh.e_phoff = sizeof(eh);
    eh.e_phentsize = sizeof(elf::Elf64Phdr);
    eh.e_phnum = 3;
    elf::Elf64Phdr ph[] = {
        {elf::kPtLoad, elf::kPfR | elf::kPfX, 0, 0, 0, 4096, 4096, 65536},
        {elf::kPtLoad, elf::kPfR | elf::kPfW, 0, 0x20000, 0, 0, 8192, 65536},
        {elf::kPtGnuRelro, elf::kPfR, 0, 0x20000, 0, 0, 4096, 1},
    };
    elf::ElfSourceBlob blob;
    blob.bytes.resize(4096);
    std::memcpy(blob.bytes.data(), &eh, sizeof(eh));
    std::memcpy(blob.bytes.data() + sizeof(eh), ph, sizeof(ph));
    GuestModule image;
    std::string error;
    CHECK(elf::map_a64_image(blob, &image, &error));
    auto data = reinterpret_cast<volatile uint8_t*>(image.load_bias + split);
    CHECK((image.load_bias + split) % getpagesize() == 0);
    data[-1] = 17;
    CHECK(elf::protect_a64_image(&image, &error));
    data[0] = 42;
    CHECK(data[-1] == 17 && data[0] == 42);
#ifdef __APPLE__
    mach_vm_address_t addr = image.load_bias + split - 1;
    mach_vm_size_t size;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    CHECK(mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
                         reinterpret_cast<vm_region_info_t>(&info), &count, &object) == KERN_SUCCESS);
    CHECK(addr + size == image.load_bias + split && info.protection == VM_PROT_READ);
    if (object) mach_port_deallocate(mach_task_self(), object);
    // A genuine TLS alignment requirement must still win over compatibility.
    if (getpagesize() == 16384) {
        elf::Elf64Phdr tls{elf::kPtTls, elf::kPfR, 0, 0x20000, 0, 0, 16, 16384};
        ++eh.e_phnum;
        std::memcpy(blob.bytes.data(), &eh, sizeof(eh));
        std::memcpy(blob.bytes.data() + sizeof(eh) + sizeof(ph), &tls, sizeof(tls));
        GuestModule aligned;
        CHECK(!elf::map_a64_image(blob, &aligned, &error));
        CHECK(error.find("data alignment") != std::string::npos);
    }
#endif
}

static void libc_checks() {
    std::unordered_map<std::string, void*> imports;
    register_arm64_libc([&](const char* name, void* fn) { imports[name] = fn; });
    auto copy = reinterpret_cast<size_t (*)(char*, const char*, size_t, size_t)>(imports.at("__strlcpy_chk"));
    char dest[] = "abcd";
    CHECK(copy(dest, "123456", 0, sizeof(dest)) == 6 && !std::strcmp(dest, "abcd"));
    CHECK(copy(dest, "123456", 4, sizeof(dest)) == 6 && !std::strcmp(dest, "123"));

    const wchar_t* wide = L"test";
    uint32_t state[2]{0, 42};
    CHECK(arm64_wcsrtombs(dest, &wide, 2, state) == 2 && !std::wcscmp(wide, L"st"));
    CHECK(arm64_wcsrtombs(dest, &wide, sizeof(dest), state) == 2 && !wide);
    CHECK(!std::strcmp(dest, "st") && state[1] == 42);
    FILE* file = std::tmpfile();
    CHECK(file && std::fputs("abc\ndef", file) >= 0);
    std::rewind(file);
    CHECK(checked_fgets(dest, sizeof(dest), file, sizeof(dest)) == dest && !std::strcmp(dest, "abc\n"));
    CHECK(checked_fgets(dest, 3, file, sizeof(dest)) == dest && !std::strcmp(dest, "de"));
    std::fclose(file);

    Arm64AltStack old{}, stack{0x2000, 0, 8192};
    CHECK(!arm64_sigaltstack(&stack, &old) && old.flags == 2);
    std::thread worker([] {
        Arm64AltStack local{};
        CHECK(!arm64_sigaltstack(nullptr, &local) && local.flags == 2);
    });
    worker.join();
    stack.flags = 4;
    CHECK(arm64_sigaltstack(&stack, nullptr) == EINVAL);
    stack = {0, 0, 1024};
    CHECK(arm64_sigaltstack(&stack, nullptr) == ENOMEM);
    stack = {0, 2, 0};
    CHECK(!arm64_sigaltstack(&stack, &old) && old.size == 8192 && old.sp == 0x2000);
}

static void proc_maps() {
    CHECK(procfs::is_maps("/proc/self/maps") && procfs::is_maps("/proc/thread-self/maps"));
    CHECK(procfs::is_maps("/proc/" + std::to_string(getpid()) + "/maps"));
    CHECK(!procfs::is_maps("/proc/1/mem") && !procfs::is_maps("/proc/self/maps.bak"));
    GuestModule image;
    image.canonical_id = "/test/libsample.so";
    image.load_bias = 0x10000000;
    image.has_relro = true;
    image.relro_vaddr = 0x2000;
    image.relro_memsz = 0x1000;
    elf::Elf64Phdr ph{};
    ph.p_type = elf::kPtLoad;
    ph.p_flags = elf::kPfR | elf::kPfX;
    ph.p_filesz = ph.p_memsz = 0x2000;
    image.phdrs.push_back(ph);
    ph.p_flags = elf::kPfR | elf::kPfW;
    ph.p_vaddr = ph.p_offset = 0x2000;
    ph.p_memsz = 0x4000;
    image.phdrs.push_back(ph);
    procfs::publish(std::make_shared<GuestModule>(std::move(image)), "arm64");
    const auto text = procfs::maps();
    CHECK(text.find("10000000-10002000 r-xp 00000000") != text.npos);
    CHECK(text.find("10002000-10003000 r--p 00002000") != text.npos);
    CHECK(text.find("10003000-10004000 rw-p 00003000") != text.npos);
    CHECK(text.find("10004000-10006000 rw-p 00000000") != text.npos);
    CHECK(text.find("[anon:.bss]") != text.npos && text.find("/test/") == text.npos);
    int fd = procfs::open_at(AT_FDCWD, "/proc/self/maps", O_RDONLY | O_CLOEXEC, 0);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    CHECK(write(fd, "x", 1) < 0 && errno == EBADF);
    CHECK(procfs::open_maps(O_WRONLY) == -1 && errno == EACCES);
    const auto page = size_t(getpagesize());
    auto* base = reinterpret_cast<char*>(0x20000000);
    procfs::mapped(base, 3 * page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    procfs::protected_range(base + page, page, PROT_READ | PROT_EXEC);
    auto changed = procfs::maps();
    CHECK(changed.find(" r-xp ", text.size()) != text.npos);
    procfs::unmapped(base + page, page);
    CHECK(procfs::maps().find(" r-xp ", text.size()) == text.npos);
    procfs::unmapped(base, 3 * page);
    CHECK(procfs::maps() == text);
    std::string copy(text.size(), 0);
    CHECK(read(fd, copy.data(), copy.size()) == ssize_t(copy.size()) && copy == text);
    close(fd);
}

static void packed_relocation() {
    alignas(8) std::array<uint8_t, 16> bytes{};
    GuestModule module;
    module.load_bias = reinterpret_cast<uintptr_t>(bytes.data());
    module.load_ranges.push_back({module.load_bias, module.load_bias + bytes.size(), elf::kPfW});
    elf::Elf64Rela rel{4, elf::kRAArch64Relative, 13};
    module.rela = &rel;
    module.rela_count = 1;
    std::string error;
    CHECK(elf::relocate_a64(&module, {}, {}, &error));
    uint64_t value = 0;
    std::memcpy(&value, bytes.data() + 4, sizeof(value));
    CHECK(value == module.load_bias + 13);
    CHECK(!bytes[3] && !bytes[12]);
    rel.r_offset = 9;
    CHECK(!elf::relocate_a64(&module, {}, {}, &error));
    rel.r_offset = 4;
    module.load_ranges[0].elf_flags = elf::kPfR;
    CHECK(!elf::relocate_a64(&module, {}, {}, &error));
}

static void targeted_signal() {
    constexpr unsigned sig = 30;
    constexpr uint64_t bit = 1ull << (sig - 1);
    Arm64Action action{0, 0x1000, 0, 0};
    CHECK(arm64_sigaction(sig, &action, nullptr) == 0);
    CHECK(arm64_sigaction(9, &action, nullptr) == -1);
    std::promise<uintptr_t> target;
    std::promise<void> sent;
    std::thread receiver([&] {
        auto& signals = Arm64Signals::current();
        int delivered = 0;
        signals.attach(&delivered, [](void* data, uintptr_t pc, unsigned n, const void*, uint64_t) {
            CHECK(pc == 0x1000 && n == sig);
            ++*static_cast<int*>(data);
            CHECK(!Arm64Signals::current().poll());
        });
        CHECK(signals.change_mask(0, &bit, nullptr) == 0);
        target.set_value(uintptr_t(pthread_self()));
        sent.get_future().wait();
        CHECK(!signals.poll());
        signals.suspend(0);
        uint64_t restored = 0;
        CHECK(signals.change_mask(2, nullptr, &restored) == 0);
        CHECK(restored == bit && delivered == 1);
    });
    auto tid = target.get_future().get();
    CHECK(Arm64Signals::send(tid, sig) == 0);
    CHECK(Arm64Signals::send(tid, sig) == 0); // standard signals coalesce
    sent.set_value();
    receiver.join();
    CHECK(Arm64Signals::send(tid, 0) == ESRCH);
}

static void guest_destructors() {
    Arm64AtExit registry;
    std::vector<uintptr_t> order;
    registry.add(1, 100, 7);
    registry.add(2, 200, 8);
    registry.add(3, 300, 7);
    auto record = [&](uintptr_t pc, uintptr_t arg) {
        CHECK(arg == 100*pc);
        order.push_back(pc);
        if (pc == 3) registry.add(4, 400, 7);
        return true;
    };
    CHECK(registry.finalize(7, record));
    CHECK((order == std::vector<uintptr_t>{3, 4, 1}));
    CHECK(registry.finalize(0, record));
    CHECK(registry.finalize(0, record));
    CHECK((order == std::vector<uintptr_t>{3, 4, 1, 2}));
}

static void guest_compression() {
    std::unordered_map<std::string,void*> functions;
    struct Counts { int allocs = 0, frees = 0; } counts;
    Arm64Zlib<[](uintptr_t pc, uintptr_t opaque, uintptr_t a, uintptr_t b) -> uintptr_t {
        auto& stats = *reinterpret_cast<Counts*>(opaque);
        if (pc == 0x1000) {
            ++stats.allocs;
            return uintptr_t(std::calloc(a,b));
        }
        CHECK(pc == 0x2000);
        ++stats.frees;
        std::free(reinterpret_cast<void*>(a));
        return 0;
    }>::install([&](auto name, auto fn) { functions[name] = fn; });

    auto init = reinterpret_cast<decltype(&::inflateInit_)>(functions.at("inflateInit_"));
    auto copy = reinterpret_cast<decltype(&::inflateCopy)>(functions.at("inflateCopy"));
    auto decode = reinterpret_cast<decltype(&::inflate)>(functions.at("inflate"));
    auto end = reinterpret_cast<decltype(&::inflateEnd)>(functions.at("inflateEnd"));
    const uint8_t compressed[] = {120,156,203,72,205,201,201,7,0,6,44,2,21};
    for (bool custom : {false, true}) {
        z_stream s{};
        if (custom) {
            s.zalloc = reinterpret_cast<alloc_func>(0x1000);
            s.zfree = reinterpret_cast<free_func>(0x2000);
            s.opaque = &counts;
        }
        auto orig = s;
        CHECK(init(&s, ZLIB_VERSION, sizeof(s)) == Z_OK);
        z_stream duplicate{};
        CHECK(copy(&duplicate, &s) == Z_OK);
        CHECK(duplicate.zalloc == orig.zalloc && duplicate.zfree == orig.zfree &&
              duplicate.opaque == orig.opaque);
        CHECK(end(&duplicate) == Z_OK);
        uint8_t out[16]{};
        s.next_in = const_cast<uint8_t*>(compressed);
        s.avail_in = sizeof(compressed);
        s.next_out = out;
        s.avail_out = sizeof(out);
        CHECK(decode(&s, Z_FINISH) == Z_STREAM_END);
        CHECK(s.total_out == 5 && !std::memcmp(out, "hello", 5));
        CHECK(end(&s) == Z_OK);
        CHECK(s.zalloc == orig.zalloc && s.zfree == orig.zfree && s.opaque == orig.opaque);
    }
    CHECK(counts.allocs > 0 && counts.allocs == counts.frees);

    int rejected_fd = -1;
    auto reject = [&](int fd, const char*) -> gzFile {
        rejected_fd = fd;
        CHECK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
        errno = ENOMEM;
        return nullptr;
    };
    CHECK(!open_guest_gzip("/dev/null", "rbe", reject));
    CHECK(rejected_fd >= 0 && errno == ENOMEM);
    CHECK(fcntl(rejected_fd, F_GETFD) == -1 && errno == EBADF);
}

static void guest_libdl() {
    dl::State state;
    auto dep = std::make_shared<GuestModule>();
    GuestModule a, b;
    a.dependencies = {dep};
    b.dependencies = {dep};
    dep->load_ranges.push_back({0x1000, 0x1800, elf::kPfX});
    a.load_ranges.push_back({0x2000, 0x2800, elf::kPfX});
    a.cfi_check = 0x2000;
    state.publish(*dep);
    CHECK(!state.shadow_size());
    state.publish(a);
    state.publish(b);
    CHECK(state.shadow_size() && state.check_for(0x2100) == a.cfi_check);
    CHECK(!state.check_for(0x1100));
    auto first = state.open(a, 0);
    CHECK(first && !state.visible(a, true));
    CHECK(first == state.open(a, dl::global) && state.visible(a, true));
    auto second = state.open(b, 0);
    CHECK(state.close(first) && state.visible(a));
    CHECK(state.close(first) && !state.visible(a) && state.visible(*dep));
    CHECK(!state.close(first) && !state.open(a, dl::no_load));
    CHECK(state.close(second) && !state.visible(*dep));
    auto [adds, subs] = state.counts();
    CHECK(adds == 3 && subs == 3);
    state.pin(b);
    auto reopened = state.open(a, 0);
    CHECK(reopened && reopened != first && state.close(reopened));
    CHECK(state.visible(b) && state.visible(*dep));
    CHECK(dl::matches_version("libc.so", "__tls_get_addr", "LIBC_R", true));
    CHECK(!dl::matches_version("libc.so", "__tls_get_addr", "LIBC_R", false));
    CHECK(dl::matches_version("libc.so", "__tls_get_addr", "LIBC_Q", false));
    CHECK(!dl::matches_version("libdl.so", "strlen", "LIBC", true));
}

static void jni_symbol_scope() {
    dl::State state;
    auto other = std::make_shared<GuestModule>();
    auto root = std::make_shared<GuestModule>();
    auto dep = std::make_shared<GuestModule>();
    root->dependencies = {dep};
    dl::Modules images{other, root, dep};
    uintptr_t pc = 0x1000;
    for (const auto& m : images) {
        m->state = ModuleState::Ready;
        m->phdrs.resize(1);
        m->load_ranges.push_back({pc, pc + 0x800, elf::kPfX});
        state.publish(*m, m == dep ? root : m);
        pc += 0x1000;
    }
    state.pin(*other);
    state.pin(*root);
    CHECK(state.visible(*other) && !state.visible(*other, true));
    CHECK(!state.visible(*dep, true));
    CHECK(state.relocation_scope(*root, images) == dl::Scope({root.get(), dep.get()}));
    CHECK(state.default_scope(images, 0, 0, false).empty());
    CHECK(state.default_scope(images, 0, 0x3004, false) == dl::Modules({root, dep}));
    CHECK(state.default_scope(images, 0, 0x2004, true) == dl::Modules({dep}));
    CHECK(state.default_scope(images, 0, 0x3004, true).empty());
    state.pin(*other, true);
    state.pin(*other);  // A local reopen must preserve an explicit global promotion.
    CHECK(state.default_scope(images, 0, 0x2004, false) == images);
    CHECK(state.relocation_scope(*root, images).front() == other.get());
    dep->dt_flags_1 |= elf::kDf1Global;
    state.pin(*root);
    CHECK(state.visible(*dep, true) && !state.visible(*root, true));
}

static void jni_dependency_exports() {
    // A single SysV hash bucket with one exported symbol per image.
    constexpr uint32_t hash[] = {1, 2, 1, 0, 0};
    constexpr char method[] = "Java_example_Bridge_call";
    elf::Elf64Sym symbols[2]{};
    symbols[1].st_shndx = 1;
    symbols[1].st_info = (elf::kStbGlobal << 4) | elf::kSttFunc;
    symbols[1].st_value = 8;
    auto image = [&](uintptr_t base, const char* name) {
        auto module = std::make_shared<GuestModule>();
        module->state = ModuleState::Ready;
        module->load_bias = base;
        module->strtab = name;
        module->strsz = std::strlen(name) + 1;
        module->sysv_hash = hash;
        module->symtab = symbols;
        module->sym_count_hint = 2;
        return module;
    };
    auto root = image(0x1000, "wrapper");
    auto first = image(0x2000, "JNI_OnLoad");
    auto second = image(0x3000, method);
    auto leaf = image(0x4000, method);
    auto unrelated = image(0x5000, "Java_example_Other_call");
    root->dependencies = {first, second};
    first->dependencies = {leaf};
    leaf->dependencies = {first};
    CHECK(dl::lookup_art_symbol(*root, method).address == 0x3008);
    CHECK(!dl::lookup_art_symbol(*root, "JNI_OnLoad").found);
    CHECK(dl::lookup_art_symbol(*first, "JNI_OnLoad").address == 0x2008);
    CHECK(!dl::lookup_art_symbol(*root, unrelated->strtab).found);
    CHECK(dl::lookup_art_symbol(*unrelated, unrelated->strtab).found);
    root->dependencies.pop_back();
    CHECK(dl::lookup_art_symbol(*root, method).address == 0x4008);
    CHECK(!dl::lookup_art_symbol(*root, "Java_example_absent").found);
    root->dependencies.push_back(leaf);
    first->strtab = method;
    first->strsz = sizeof(method);
    CHECK(dl::lookup_art_symbol(*root, method).address == 0x2008);
    root->strtab = method;
    root->strsz = sizeof(method);
    CHECK(dl::lookup_art_symbol(*root, method).address == 0x1008);
    leaf->dependencies.clear();
}

static void retire_images() {
    dl::State state;
    auto a = std::make_shared<GuestModule>();
    auto b = std::make_shared<GuestModule>();
    auto provider = std::make_shared<GuestModule>();
    a->dependencies = {b};
    b->dependencies = {a};
    b->record_provider(provider.get());
    dl::Modules images{a, b, provider};
    for (auto& image : images) state.publish(*image);
    state.initialized(*provider);
    state.initialized(*b);
    state.initialized(*a);
    void* first = state.open(*a, 0);
    void* other = state.open(*provider, 0);
    CHECK(state.close(other) && state.visible(*provider));
    CHECK(state.take_retired(images).empty());
    {
        dl::State::Guard use(state);
        CHECK(state.close(first));
        CHECK(state.take_retired(images).empty());
    }
    const auto retired = state.take_retired(images);
    CHECK(images.empty() && retired.size() == 3);
    CHECK(retired[0] == a && retired[1] == b && retired[2] == provider);
    for (auto& image : retired) {
        state.forget(*image);
        dl::release_image(*image);
    }
    CHECK(a->dependencies.empty() && b->dependencies.empty() && b->providers.empty());
    CHECK(!state.open(*a, 0));

    GuestModule self, sticky;
    self.load_ranges.push_back({0x3000, 0x3800, elf::kPfX});
    sticky.dt_flags_1 = elf::kDf1NoDelete;
    state.publish(self);
    state.publish(sticky);
    auto token = state.open(self, dl::global);
    CHECK(token && state.close(token, 0x3004) && state.visible(self, true));
    CHECK(state.close(state.open(sticky, 0)) && state.visible(sticky));

    uintptr_t fini[]{1, 0, UINTPTR_MAX, 2};
    self.constructors_done = true;
    self.fini_func = 3;
    self.fini_array = fini;
    self.fini_array_count = 4;
    int order = 0;
    CHECK(dl::run_fini(self, [&](uintptr_t pc) { order = order * 10 + pc; return true; }));
    CHECK(order == 213);

    auto& tls = GuestTlsRegistry::instance();
    int value = 5;
    auto id = tls.register_module(&value, sizeof(value), sizeof(value), alignof(int));
    CHECK(*static_cast<int*>(tls.get_tls_addr(id, 0)) == value);
    std::thread retire([&] { tls.unregister_module(id); });
    retire.join();
    CHECK(!tls.peek_tls_block(id) && !tls.get_tls_addr(id, 0));
}

static void condition_reacquire() {
    Arm64Condition condition;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    CHECK(!pthread_cond_init(&condition.cv, nullptr));
    CHECK(!pthread_mutex_lock(&mutex));
    std::thread producer([&] {
        CHECK(!pthread_mutex_lock(&mutex));
        // Let the host poll expire while the waiter is unable to reacquire
        // the mutex. A guest pthread_cond_wait has no such timeout.
        std::this_thread::sleep_for(std::chrono::milliseconds(70));
        CHECK(!condition.notify(true));
        CHECK(!pthread_mutex_unlock(&mutex));
    });
    CHECK(!Arm64Signals::wait(&condition, &mutex));
    CHECK(!pthread_mutex_unlock(&mutex));
    producer.join();
    CHECK(!pthread_cond_destroy(&condition.cv));
    CHECK(!pthread_mutex_destroy(&mutex));
}

static void isolated_limits() {
    namespace limits = artlet::resource_limits;
    struct rlimit host{}, after{};
    CHECK(!getrlimit(RLIMIT_NOFILE, &host));
    limits::Limit before{}, lowered{1, 2};
    CHECK(!limits::update(0, 7, &lowered, &before));
    CHECK(limits::open_max() == 1);
    CHECK(limits::update(0, 7, &before, nullptr) == -EPERM);
    CHECK(!getrlimit(RLIMIT_NOFILE, &after));
    CHECK(host.rlim_cur == after.rlim_cur && host.rlim_max == after.rlim_max);
    limits::reset();
    CHECK(limits::open_max() == before.soft);
}

static void logical_tree() {
    // Exercise cycles before mount policy is installed. A sandboxed app
    // cannot create host symlinks, even with FTS_LOGICAL.
    char root[] = "/tmp/artlet-fts-XXXXXX";
    CHECK(mkdtemp(root));
    const auto loop = std::string(root) + "/loop";
    const auto dangling = std::string(root) + "/missing";
    CHECK(!symlink(".", loop.c_str()));
    CHECK(!symlink("absent", dangling.c_str()));
    char* paths[]{root, nullptr};
    int error = 0;
    auto* tree = walk::tree_open(nullptr, paths, 2 /* FTS_LOGICAL */, 0, error);
    CHECK(tree && !error);
    auto* parent = walk::tree_read(tree, error);
    CHECK(parent && parent->info == 1);
    int count = 0, cycles = 0, broken = 0;
    while (auto* item = walk::tree_read(tree, error)) {
        CHECK(++count <= 3);
        if (item->info == 2 /* FTS_DC */ && item->cycle == parent) ++cycles;
        if (item->info == 13 /* FTS_SLNONE */) ++broken;
    }
    CHECK(!error && count == 3 && cycles == 1 && broken == 1);
    CHECK(!walk::tree_close(tree));
    CHECK(!unlink(dangling.c_str()) && !unlink(loop.c_str()) && !rmdir(root));
}

static void guest_frames() {
    constexpr auto lookup = +[](const void* pc, Dl_info* info) -> int {
        if (uintptr_t(pc) < 0x1000 || uintptr_t(pc) >= 0x2000) return 0;
        info->dli_fname = "/data/app/libstripped.so";
        info->dli_fbase = reinterpret_cast<void*>(0x1000);
        return 1;
    };
    alignas(16) uintptr_t chain[4]{};
    const auto start = uintptr_t(chain);
    chain[0] = start + 16;
    chain[1] = 0x1084;
    chain[2] = start;  // Corrupt parent link points back down the stack.
    chain[3] = 0x1104;
    trace::Stack stack{start, start + sizeof(chain), start, 0x1004, 4};
    void* frames[5]{};
    CHECK(trace::capture(frames, 5, stack, lookup) == 3);
    CHECK(uintptr_t(frames[0]) == 0x1000 && uintptr_t(frames[2]) == 0x1100);
    char** labels = trace::symbols(frames, 3, lookup);
    CHECK(labels && std::strstr(labels[1], "libstripped.so(+0x80)"));
    std::free(labels);
    for (auto fp : {start - 16, start + 1, stack.top - 8, UINTPTR_MAX}) {
        stack.fp = fp;
        CHECK(trace::capture(frames, 5, stack, lookup) == 1);
    }
    stack.lr = 0x2004;  // A return address outside Guest modules ends the trace.
    CHECK(trace::capture(frames, 5, stack, lookup) == 0);
}

int main() {
    guest_frames();
    isolated_limits();
    logical_tree();
    image_reads();
    large_load_alignment();
    condition_reacquire();
    libc_checks();
    proc_maps();
    guest_destructors();
    guest_compression();
    guest_libdl();
    jni_symbol_scope();
    jni_dependency_exports();
    retire_images();
    CHECK(bionic_ctype[0] == 0 && bionic_ctype[256] == 0);
    CHECK(bionic_ctype['9' + 1] == 4 && bionic_ctype['A' + 1] == 65);
    packed_relocation();
    targeted_signal();
}
