#include "guest/translate/stub_arena.hpp"

#include <sys/mman.h>

#include <cstdio>
#include <cstdlib>

namespace artlet::guest::translate {

namespace {

constexpr uint32_t make_a64_svc(uint32_t imm16) {
    return 0xD4000001u | ((imm16 & 0xFFFFu) << 5);
}

constexpr uint32_t kA64Ret = 0xD65F03C0u;
constexpr uint32_t kA64LdrX0X0Plus8 = 0xF9400400u;  // ldr x0, [x0, #8]
constexpr size_t kStubBytes = 8;
constexpr size_t kArenaBytes = 256 * 1024;  // 32,768 synthetic AArch64 host stubs

}  // namespace

StubArena& StubArena::instance() {
    static StubArena* inst = new StubArena();
    return *inst;
}

StubArena::StubArena() {
    void* mem = ::mmap(nullptr, kArenaBytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        std::fprintf(stderr, "[Artlet][ARM64] Failed to mmap StubArena\n");
        std::abort();
    }
    code_ = static_cast<uint32_t*>(mem);
    base_addr_ = reinterpret_cast<uint64_t>(code_);
    capacity_bytes_ = kArenaBytes;
    max_slots_ = kArenaBytes / kStubBytes;

    // Allocate the maximum capacity once, without touching unused pages.
    // Readers access only immutable published elements, never vector metadata.
    entries_.reserve(max_slots_);

    // Slot 0: return sentinel (SVC #0x7F01; RET)
    code_[0] = make_a64_svc(kSvcReturnSentinel);
    code_[1] = kA64Ret;
    entries_.push_back({"<return_sentinel>", nullptr});

    // Slot 1: dynamic R_AARCH64_TLSDESC resolver (SVC #0x7F02; RET)
    code_[2] = make_a64_svc(kSvcTlsDescDynamic);
    code_[3] = kA64Ret;
    entries_.push_back({"<tlsdesc_dynamic>", nullptr});

    // Slot 2: static R_AARCH64_TLSDESC resolver (LDR x0, [x0, #8]; RET)
    code_[4] = kA64LdrX0X0Plus8;
    code_[5] = kA64Ret;
    entries_.push_back({"<tlsdesc_static>", nullptr});
    base_entries_ = entries_.data();
    published_.store(entries_.size(), std::memory_order_release);
}

uint64_t StubArena::allocate_stub(const std::string& name, HostCallHandler handler) {
    std::lock_guard<std::mutex> lock(mu_);
    if (entries_.size() >= max_slots_) {
        std::fprintf(stderr, "[Artlet][ARM64] StubArena exhausted (%zu slots)\n", max_slots_);
        std::abort();
    }
    const size_t slot = entries_.size();
    code_[slot * 2 + 0] = make_a64_svc(kSvcHostCall);
    code_[slot * 2 + 1] = kA64Ret;
    entries_.push_back({name, std::move(handler)});
    published_.store(entries_.size(), std::memory_order_release);
    return base_addr_ + slot * kStubBytes;
}

const HostCallHandler* StubArena::handler_at(uint64_t svc_pc) const {
    const uint64_t offset = svc_pc - base_addr_;
    if (offset >= capacity_bytes_ || offset % kStubBytes != 0) return nullptr;
    const size_t slot = static_cast<size_t>(offset / kStubBytes);
    if (slot < 3 || slot >= published_.load(std::memory_order_acquire)) return nullptr;
    const auto& handler = base_entries_[slot].handler;
    return handler ? &handler : nullptr;
}

bool StubArena::lookup_handler(uint64_t svc_pc, HostCallHandler* out_handler,
                               std::string* out_name) const {
    const auto* handler = handler_at(svc_pc);
    if (!handler) return false;
    if (out_handler) *out_handler = *handler;
    if (out_name) *out_name = base_entries_[(svc_pc - base_addr_) / kStubBytes].name;
    return true;
}

size_t StubArena::stub_count() const {
    return published_.load(std::memory_order_acquire);
}

}  // namespace artlet::guest::translate
