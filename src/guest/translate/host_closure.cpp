#include "guest/translate/host_closure.hpp"
#include "guest/libdl.hpp"
#include "platform/startup_trace.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <xbyak/xbyak.h>

#include "guest/translate/dynarmic_engine.hpp"
#include "guest/translate/jni_bridge.hpp"

namespace artlet::guest::translate {

namespace {

constexpr size_t kExecArenaBytes = 256 * 1024;  // ~4,000 cached x86_64 host->guest closures

struct ThunkCodeGen : Xbyak::CodeGenerator {
    ThunkCodeGen(void* dst, size_t max_bytes, const void* desc_ptr, const void* dispatch_fn)
        : Xbyak::CodeGenerator(max_bytes, dst) {
        // SysV x86_64 entry: [rsp] is return address -> rsp % 16 == 8.
        // Stack arguments begin at [rsp + 8].
        lea(r10, ptr[rsp + 8]);
        // Subtract 200 bytes -> rsp % 16 == 0 (exact 16-byte alignment before call & for xmm[]).
        sub(rsp, 200);

        mov(qword[rsp + 0], rdi);
        mov(qword[rsp + 8], rsi);
        mov(qword[rsp + 16], rdx);
        mov(qword[rsp + 24], rcx);
        mov(qword[rsp + 32], r8);
        mov(qword[rsp + 40], r9);
        mov(qword[rsp + 48], r10);

        movdqa(ptr[rsp + 64 + 0 * 16], xmm0);
        movdqa(ptr[rsp + 64 + 1 * 16], xmm1);
        movdqa(ptr[rsp + 64 + 2 * 16], xmm2);
        movdqa(ptr[rsp + 64 + 3 * 16], xmm3);
        movdqa(ptr[rsp + 64 + 4 * 16], xmm4);
        movdqa(ptr[rsp + 64 + 5 * 16], xmm5);
        movdqa(ptr[rsp + 64 + 6 * 16], xmm6);
        movdqa(ptr[rsp + 64 + 7 * 16], xmm7);

        mov(rdi, reinterpret_cast<uint64_t>(desc_ptr));
        mov(rsi, rsp);
        mov(rax, reinterpret_cast<uint64_t>(dispatch_fn));
        call(rax);

        mov(rax, qword[rsp + 0]);
        mov(rdx, qword[rsp + 8]);
        movdqa(xmm0, ptr[rsp + 64]);

        add(rsp, 200);
        ret();
    }
};

}  // namespace

HostClosurePool& HostClosurePool::instance() {
    static HostClosurePool* inst = new HostClosurePool();
    return *inst;
}

HostClosurePool::HostClosurePool() {
    // Dual-map a single memfd as separate RW (writer) and RX (executor) views:
    // strictly W^X (zero RWX pages) AND 100% race-free while other threads execute live closures.
    arena_fd_ = ::memfd_create("artlet-arm64-closures", MFD_CLOEXEC);
    if (arena_fd_ < 0 || ::ftruncate(arena_fd_, static_cast<off_t>(kExecArenaBytes)) != 0) {
        std::fprintf(stderr, "[Artlet][ARM64] Failed to create memfd for HostClosurePool\n");
        std::abort();
    }
    void* rw = ::mmap(nullptr, kExecArenaBytes, PROT_READ | PROT_WRITE, MAP_SHARED, arena_fd_, 0);
    void* rx = ::mmap(nullptr, kExecArenaBytes, PROT_READ | PROT_EXEC, MAP_SHARED, arena_fd_, 0);
    if (rw == MAP_FAILED || rx == MAP_FAILED) {
        std::fprintf(stderr, "[Artlet][ARM64] Failed to dual-map HostClosurePool\n");
        std::abort();
    }
    rw_view_ = static_cast<uint8_t*>(rw);
    rx_view_ = static_cast<uint8_t*>(rx);
    exec_capacity_ = kExecArenaBytes;
}

void HostClosurePool::dispatch_trampoline(const Descriptor* desc, SysVCallPack* pack) {
    if (!desc || !pack) return;

    Aapcs64CallFrame frame{};
    size_t host_gpr = 0;
    size_t host_xmm = 0;
    const auto* host_stack = reinterpret_cast<const uint64_t*>(pack->stack_args);
    size_t host_stack_idx = 0;

    size_t guest_gpr = 0;
    size_t guest_vr = 0;

    auto read_host_gpr = [&]() -> uint64_t {
        if (host_gpr < 6) return pack->gpr[host_gpr++];
        return host_stack[host_stack_idx++];
    };
    auto read_host_xmm = [&]() -> A64Vector {
        if (host_xmm < 8) return pack->xmm[host_xmm++];
        A64Vector v{host_stack[host_stack_idx++], 0};
        return v;
    };

    auto push_guest_gpr = [&](uint64_t val) {
        if (guest_gpr < 8) {
            frame.x[guest_gpr++] = val;
        } else {
            frame.stack_args.push_back(val);
        }
    };
    auto push_guest_vr = [&](A64Vector val) {
        if (guest_vr < 8) {
            frame.v[guest_vr++] = val;
        } else {
            frame.stack_args.push_back(val[0]);
        }
    };

    if (desc->kind == HostClosureKind::JniOnLoad || desc->kind == HostClosureKind::JniOnUnload) {
        // Both lifecycle hooks receive the guest VM and a reserved argument.
        auto* host_vm = reinterpret_cast<void*>(read_host_gpr());
        uint64_t reserved = read_host_gpr();
        void* guest_vm = JniArm64Bridge::instance().wrap_host_vm(host_vm);
        push_guest_gpr(reinterpret_cast<uint64_t>(guest_vm));
        push_guest_gpr(reserved);
    } else {
        if (desc->kind == HostClosureKind::JniRegular) {
            // Regular JNI: prepend (Guest JNIEnv*, jobject/jclass).
            auto* host_env = reinterpret_cast<void*>(read_host_gpr());
            uint64_t obj_or_cls = read_host_gpr();
            void* guest_env = JniArm64Bridge::instance().wrap_host_env(host_env);
            push_guest_gpr(reinterpret_cast<uint64_t>(guest_env));
            push_guest_gpr(obj_or_cls);
        }

        for (char p : desc->shorty.params) {
            switch (p) {
                case 'F':
                case 'D':
                    push_guest_vr(read_host_xmm());
                    break;
                case 'Z':
                    push_guest_gpr(read_host_gpr() & 0xFFull);
                    break;
                case 'B':
                    push_guest_gpr(static_cast<uint64_t>(static_cast<int8_t>(read_host_gpr())));
                    break;
                case 'C':
                    push_guest_gpr(read_host_gpr() & 0xFFFFull);
                    break;
                case 'S':
                    push_guest_gpr(static_cast<uint64_t>(static_cast<int16_t>(read_host_gpr())));
                    break;
                case 'I':
                    push_guest_gpr(static_cast<uint64_t>(static_cast<int32_t>(read_host_gpr())));
                    break;
                case 'J':
                case 'L':
                default:
                    push_guest_gpr(read_host_gpr());
                    break;
            }
        }
    }

    if (desc->kind == HostClosureKind::JniOnLoad) {
        artlet::startup::Span timing("jni_onload_begin", "jni_onload_end");
        GuestThreadContext::current().invoke_guest(desc->guest_pc, frame);
    } else {
        GuestThreadContext::current().invoke_guest(desc->guest_pc, frame);
    }

    pack->gpr[0] = 0;
    pack->gpr[1] = 0;
    pack->xmm[0] = {0, 0};

    const char ret = desc->shorty.ret;
    switch (ret) {
        case 'V':
            break;
        case 'F':
            pack->xmm[0] = {frame.ret_v[0][0] & 0xFFFFFFFFull, 0};
            break;
        case 'D':
            pack->xmm[0] = frame.ret_v[0];
            break;
        case 'Z':
            pack->gpr[0] = frame.ret_x[0] & 0xFFull;
            break;
        case 'B':
            pack->gpr[0] = static_cast<uint64_t>(static_cast<int8_t>(frame.ret_x[0]));
            break;
        case 'C':
            pack->gpr[0] = frame.ret_x[0] & 0xFFFFull;
            break;
        case 'S':
            pack->gpr[0] = static_cast<uint64_t>(static_cast<int16_t>(frame.ret_x[0]));
            break;
        case 'I':
            pack->gpr[0] = static_cast<uint64_t>(static_cast<int32_t>(frame.ret_x[0]));
            break;
        case 'J':
        case 'L':
        default:
            pack->gpr[0] = frame.ret_x[0];
            pack->gpr[1] = frame.ret_x[1];
            break;
    }
}

void* HostClosurePool::emit_x86_64_thunk_locked(const Descriptor* desc) {
    constexpr size_t kMaxThunkBytes = 256;
    const size_t aligned_off = (exec_used_ + 15u) & ~static_cast<size_t>(15u);
    if (aligned_off + kMaxThunkBytes > exec_capacity_) {
        std::fprintf(stderr, "[Artlet][ARM64] HostClosurePool exhausted (%zu bytes)\n",
                     exec_capacity_);
        std::abort();
    }

    uint8_t* rw_dst = rw_view_ + aligned_off;
    uint8_t* rx_dst = rx_view_ + aligned_off;
    ThunkCodeGen cg(rw_dst, kMaxThunkBytes, desc, reinterpret_cast<const void*>(&dispatch_trampoline));
    const size_t emitted = cg.getSize();
    exec_used_ = aligned_off + emitted;

    std::atomic_thread_fence(std::memory_order_release);
    __builtin___clear_cache(reinterpret_cast<char*>(rx_dst),
                            reinterpret_cast<char*>(rx_dst + emitted));
    return rx_dst;
}

void* HostClosurePool::get_or_create(uint64_t guest_pc,
                                     HostClosureKind kind,
                                     const std::string& descriptor_or_shorty) {
    const uint64_t clean_pc = strip_a64_tbi(guest_pc);
    if (clean_pc == 0) return nullptr;
    if (kind != HostClosureKind::CFunction) dl::pin_address(clean_pc);

    JniShorty parsed;
    if (kind == HostClosureKind::JniOnLoad || kind == HostClosureKind::JniOnUnload) {
        parsed.ret = kind == HostClosureKind::JniOnLoad ? 'I' : 'V';
        parsed.params = "LL";
    } else {
        parsed = parse_jni_descriptor_or_shorty(descriptor_or_shorty.c_str());
        if (!parsed.valid()) {
            std::fprintf(stderr, "[Artlet][ARM64] Invalid closure signature '%s'\n",
                         descriptor_or_shorty.c_str());
            return nullptr;
        }
    }

    const std::string key = std::to_string(clean_pc) + ":" +
                            std::to_string(static_cast<int>(kind)) + ":" +
                            parsed.ret + parsed.params;

    std::lock_guard<std::mutex> lock(mu_);
    if (auto it = cache_.find(key); it != cache_.end()) {
        return it->second;
    }

    descriptors_.push_back(Descriptor{clean_pc, kind, parsed});
    void* thunk = emit_x86_64_thunk_locked(&descriptors_.back());
    cache_.emplace(key, thunk);
    return thunk;
}

size_t HostClosurePool::closure_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return cache_.size();
}

}  // namespace artlet::guest::translate
