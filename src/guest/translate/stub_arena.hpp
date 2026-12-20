#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace artlet::guest::translate {

class GuestThreadContext;

constexpr uint32_t kSvcRawLinuxSyscall = 0x0000;
constexpr uint32_t kSvcHostCall = 0x7F00;
constexpr uint32_t kSvcReturnSentinel = 0x7F01;
constexpr uint32_t kSvcTlsDescDynamic = 0x7F02;

using HostCallHandler = std::function<void(GuestThreadContext&)>;

// Process-wide synthetic AArch64 SVC stub table.
// Each slot is 8 bytes of host-NX readable AArch64 instructions:
//   slot 0: SVC #0x7F01; RET  (return sentinel for invoke_guest)
//   slot 1: SVC #0x7F02; RET  (dynamic R_AARCH64_TLSDESC resolver)
//   slot 2: LDR x0, [x0, #8]; RET (static R_AARCH64_TLSDESC fast resolver)
//   slot 3+: SVC #0x7F00; RET (registered host ABI / JNI / callback trampolines)
class StubArena {
public:
    static StubArena& instance();

    uint64_t return_sentinel_pc() const { return base_addr_; }
    uint64_t tlsdesc_dynamic_pc() const { return base_addr_ + 8u; }
    uint64_t tlsdesc_static_pc() const { return base_addr_ + 16u; }

    // Registers a host handler and returns its synthetic AArch64 guest callable PC.
    uint64_t allocate_stub(const std::string& name, HostCallHandler handler);

    // Immutable, arena-owned handler, valid across nested calls and new registrations.
    const HostCallHandler* handler_at(uint64_t svc_pc) const;

    // Validates that `svc_pc` lies inside this arena on an 8-byte boundary and returns its handler.
    bool lookup_handler(uint64_t svc_pc, HostCallHandler* out_handler,
                        std::string* out_name = nullptr) const;

    bool contains_pc(uint64_t pc) const {
        return pc >= base_addr_ && pc < base_addr_ + capacity_bytes_;
    }

    size_t stub_count() const;

private:
    StubArena();

    struct Entry {
        std::string name;
        HostCallHandler handler;
    };

    mutable std::mutex mu_;
    uint32_t* code_ = nullptr;
    uint64_t base_addr_ = 0;
    size_t capacity_bytes_ = 0;
    size_t max_slots_ = 0;
    std::vector<Entry> entries_;
    const Entry* base_entries_ = nullptr;
    std::atomic<size_t> published_{0};
};

}  // namespace artlet::guest::translate
