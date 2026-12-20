#include "guest/translate/lse_fallback.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include "guest/translate/aapcs64.hpp"

namespace artlet::guest::translate {

namespace {

std::memory_order order_from_ar(bool acquire, bool release) {
    if (acquire && release) return std::memory_order_acq_rel;
    if (acquire) return std::memory_order_acquire;
    if (release) return std::memory_order_release;
    return std::memory_order_relaxed;
}

uint64_t read_gpr_or_zr(const Dynarmic::A64::Jit& jit, uint32_t reg) {
    return reg == 31 ? 0ull : jit.GetRegister(reg);
}

uint64_t read_gpr_or_sp(const Dynarmic::A64::Jit& jit, uint32_t reg) {
    return reg == 31 ? jit.GetSP() : jit.GetRegister(reg);
}

void write_gpr_or_zr(Dynarmic::A64::Jit& jit, uint32_t reg, uint64_t val) {
    if (reg != 31) {
        jit.SetRegister(reg, val);
    }
}

template <typename UnsignedT, typename SignedT>
UnsignedT apply_lse_op(uint32_t opc, UnsignedT* ptr, UnsignedT rs_val, std::memory_order mo) {
    std::atomic_ref<UnsignedT> cell(*ptr);
    switch (opc) {
        case 0b000:  // LDADD
            return cell.fetch_add(rs_val, mo);
        case 0b001:  // LDCLR (bitwise clear: *ptr &= ~rs)
            return cell.fetch_and(static_cast<UnsignedT>(~rs_val), mo);
        case 0b010:  // LDEOR
            return cell.fetch_xor(rs_val, mo);
        case 0b011:  // LDSET
            return cell.fetch_or(rs_val, mo);
        case 0b100: {  // LDSMAX
            UnsignedT cur = cell.load(std::memory_order_relaxed);
            while (true) {
                SignedT a = static_cast<SignedT>(cur);
                SignedT b = static_cast<SignedT>(rs_val);
                UnsignedT next = static_cast<UnsignedT>(a > b ? a : b);
                if (cell.compare_exchange_weak(cur, next, mo, std::memory_order_relaxed)) return cur;
            }
        }
        case 0b101: {  // LDSMIN
            UnsignedT cur = cell.load(std::memory_order_relaxed);
            while (true) {
                SignedT a = static_cast<SignedT>(cur);
                SignedT b = static_cast<SignedT>(rs_val);
                UnsignedT next = static_cast<UnsignedT>(a < b ? a : b);
                if (cell.compare_exchange_weak(cur, next, mo, std::memory_order_relaxed)) return cur;
            }
        }
        case 0b110: {  // LDUMAX
            UnsignedT cur = cell.load(std::memory_order_relaxed);
            while (true) {
                UnsignedT next = cur > rs_val ? cur : rs_val;
                if (cell.compare_exchange_weak(cur, next, mo, std::memory_order_relaxed)) return cur;
            }
        }
        case 0b111: {  // LDUMIN
            UnsignedT cur = cell.load(std::memory_order_relaxed);
            while (true) {
                UnsignedT next = cur < rs_val ? cur : rs_val;
                if (cell.compare_exchange_weak(cur, next, mo, std::memory_order_relaxed)) return cur;
            }
        }
        default:
            return 0;
    }
}

template <typename UnsignedT>
UnsignedT do_swp(UnsignedT* ptr, UnsignedT rs_val, std::memory_order mo) {
    std::atomic_ref<UnsignedT> cell(*ptr);
    return cell.exchange(rs_val, mo);
}

template <typename UnsignedT>
UnsignedT do_cas(UnsignedT* ptr, UnsignedT expected, UnsignedT desired, std::memory_order mo) {
    std::atomic_ref<UnsignedT> cell(*ptr);
    UnsignedT cur = expected;
    cell.compare_exchange_strong(cur, desired, mo, std::memory_order_relaxed);
    return cur;
}

template <typename Fn>
void with_exclusive_monitor_serialization(Dynarmic::ExclusiveMonitor* monitor,
                                          size_t processor_id,
                                          uintptr_t canonical_addr,
                                          size_t access_bytes,
                                          Fn&& op) {
    if (!monitor) {
        op();
        return;
    }
    // Execute the atomic RMW while holding ExclusiveMonitor's spinlock via ReadAndMark +
    // DoExclusiveOperation so no Dynarmic LDXR/STXR can observe an ABA sequence across this write.
    while (true) {
        monitor->ReadAndMark<uint64_t>(processor_id, canonical_addr, []() { return 0ull; });
        if (monitor->DoExclusiveOperation<uint64_t>(
                processor_id, canonical_addr, [&](uint64_t) {
                    op();
                    return true;
                })) {
            break;
        }
    }
    // Also clear any reservations targeting overlapping sub-word/128-bit or tagged addresses.
    (void)access_bytes;
    monitor->Clear();
}

// Advanced SIMD SQRSHL/UQRSHL. Only the low signed byte of each shift
// lane participates. Read both vectors before writing (Rd may alias Rn/Rm).
bool rounding_saturating_shift(Dynarmic::A64::Jit& jit, uint32_t insn) {
    const bool wide = (insn >> 30) & 1;
    const bool uns = (insn >> 29) & 1;
    const unsigned bits = 8u << ((insn >> 22) & 3);
    if (!wide && bits == 64) return false;
    const auto values = jit.GetVector((insn >> 5) & 31);
    const auto shifts = jit.GetVector((insn >> 16) & 31);
    Dynarmic::A64::Vector result{};
    const uint64_t mask = UINT64_MAX >> (64 - bits);
    const __int128 one = 1;
    const __int128 lo = uns ? 0 : -(one << (bits - 1));
    const __int128 hi = (one << (uns ? bits : bits - 1)) - 1;
    bool saturated = false;
    for (unsigned pos = 0; pos < (wide ? 128u : 64u); pos += bits) {
        const unsigned half = pos / 64, offset = pos % 64;
        const auto shift = static_cast<int8_t>(shifts[half] >> offset);
        __int128 x = (values[half] >> offset) & mask;
        if (!uns && x > hi) x -= one << bits;
        if (shift < 0) {
            const unsigned right = -shift;
            x = right > bits ? 0 : (x + (one << (right - 1))) >> right;
        } else if (x) {
            if (static_cast<unsigned>(shift) >= bits)
                x = x < 0 ? lo - 1 : hi + 1;
            else
                x *= one << shift;
            saturated |= x < lo || x > hi;
            x = std::clamp(x, lo, hi);
        }
        result[half] |= (static_cast<uint64_t>(x) & mask) << offset;
    }
    jit.SetVector(insn & 31, result);
    if (saturated) jit.SetFpsr(jit.GetFpsr() | (1u << 27));  // sticky FPSR.QC
    return true;
}

bool decode_and_exec_single(Dynarmic::A64::Jit& jit,
                            uint32_t insn,
                            size_t processor_id,
                            Dynarmic::ExclusiveMonitor* monitor) {
    if ((insn & 0x9f20fc00u) == 0x0e205c00u)
        return rounding_saturating_shift(jit, insn);

    // 1. ARMv8 hint-space instructions (NOP, BTI, PACIASP/AUTIASP/XPACLRI hint encodings, etc.):
    //    0b1101_0101_0000_0011_0010_xxxx_xxxx_1111 (0xD503201F .. 0xD5032FFF)
    if ((insn & 0xFFFFF01Fu) == 0xD503201Fu) {
        return true;
    }

    // 2. ARMv8.1 LSE Atomic Memory Operations (LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN & SWP):
    //    size(31:30) 111000 A(23) R(22) 1 Rs(20:16) o3(15) opc(14:12) 00 Rn(9:5) Rt(4:0)
    //    Bit mask: (insn & 0x3F200C00) == 0x38200000
    if ((insn & 0x3F200C00u) == 0x38200000u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const bool A = ((insn >> 23) & 0x1u) != 0;
        const bool R = ((insn >> 22) & 0x1u) != 0;
        const uint32_t rs = (insn >> 16) & 0x1Fu;
        const uint32_t o3 = (insn >> 15) & 0x1u;
        const uint32_t opc = (insn >> 12) & 0x7u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const auto mo = order_from_ar(A, R);
        const uintptr_t addr = strip_a64_tbi(read_gpr_or_sp(jit, rn));
        const uint64_t rs_val = read_gpr_or_zr(jit, rs);

        if (o3 == 0) {
            uint64_t old = 0;
            const size_t bytes = size_t{1} << size;
            with_exclusive_monitor_serialization(monitor, processor_id, addr, bytes, [&]() {
                switch (size) {
                    case 0:
                        old = apply_lse_op<uint8_t, int8_t>(
                            opc, reinterpret_cast<uint8_t*>(addr), static_cast<uint8_t>(rs_val), mo);
                        break;
                    case 1:
                        old = apply_lse_op<uint16_t, int16_t>(
                            opc, reinterpret_cast<uint16_t*>(addr), static_cast<uint16_t>(rs_val), mo);
                        break;
                    case 2:
                        old = apply_lse_op<uint32_t, int32_t>(
                            opc, reinterpret_cast<uint32_t*>(addr), static_cast<uint32_t>(rs_val), mo);
                        break;
                    case 3:
                        old = apply_lse_op<uint64_t, int64_t>(
                            opc, reinterpret_cast<uint64_t*>(addr), rs_val, mo);
                        break;
                }
            });
            write_gpr_or_zr(jit, rt, old);
            return true;
        }
        if (o3 == 1 && opc == 0) {  // SWP
            uint64_t old = 0;
            const size_t bytes = size_t{1} << size;
            with_exclusive_monitor_serialization(monitor, processor_id, addr, bytes, [&]() {
                switch (size) {
                    case 0:
                        old = do_swp<uint8_t>(
                            reinterpret_cast<uint8_t*>(addr), static_cast<uint8_t>(rs_val), mo);
                        break;
                    case 1:
                        old = do_swp<uint16_t>(
                            reinterpret_cast<uint16_t*>(addr), static_cast<uint16_t>(rs_val), mo);
                        break;
                    case 2:
                        old = do_swp<uint32_t>(
                            reinterpret_cast<uint32_t*>(addr), static_cast<uint32_t>(rs_val), mo);
                        break;
                    case 3:
                        old = do_swp<uint64_t>(reinterpret_cast<uint64_t*>(addr), rs_val, mo);
                        break;
                }
            });
            write_gpr_or_zr(jit, rt, old);
            return true;
        }
    }

    // 3. ARMv8.1 LSE Compare-and-Swap (CASB/CASH/CAS):
    //    size(31:30) 001000 1 L(22) 1 Rs(20:16) o0(15) 11111 Rn(9:5) Rt(4:0)
    //    Mask: (insn & 0x3FA07C00) == 0x08A07C00
    if ((insn & 0x3FA07C00u) == 0x08A07C00u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const bool L = ((insn >> 22) & 0x1u) != 0;   // acquire
        const bool o0 = ((insn >> 15) & 0x1u) != 0;  // release
        const uint32_t rs = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const auto mo = order_from_ar(L, o0);
        const uintptr_t addr = strip_a64_tbi(read_gpr_or_sp(jit, rn));
        const uint64_t expected = read_gpr_or_zr(jit, rs);
        const uint64_t desired = read_gpr_or_zr(jit, rt);

        uint64_t old = 0;
        const size_t bytes = size_t{1} << size;
        with_exclusive_monitor_serialization(monitor, processor_id, addr, bytes, [&]() {
            switch (size) {
                case 0:
                    old = do_cas<uint8_t>(reinterpret_cast<uint8_t*>(addr),
                                          static_cast<uint8_t>(expected),
                                          static_cast<uint8_t>(desired), mo);
                    break;
                case 1:
                    old = do_cas<uint16_t>(reinterpret_cast<uint16_t*>(addr),
                                           static_cast<uint16_t>(expected),
                                           static_cast<uint16_t>(desired), mo);
                    break;
                case 2:
                    old = do_cas<uint32_t>(reinterpret_cast<uint32_t*>(addr),
                                           static_cast<uint32_t>(expected),
                                           static_cast<uint32_t>(desired), mo);
                    break;
                case 3:
                    old = do_cas<uint64_t>(reinterpret_cast<uint64_t*>(addr), expected, desired, mo);
                    break;
            }
        });
        write_gpr_or_zr(jit, rs, old);
        return true;
    }

    // 4. ARMv8.1 LSE Compare-and-Swap Pair (CASP):
    //    0 sz(30) 001000 0 L(22) 1 Rs(20:16) o0(15) 11111 Rn(9:5) Rt(4:0)
    //    Mask: (insn & 0xBFA07C00) == 0x08207C00
    if ((insn & 0xBFA07C00u) == 0x08207C00u) {
        const bool is_64 = ((insn >> 30) & 0x1u) != 0;
        const bool L = ((insn >> 22) & 0x1u) != 0;
        const bool o0 = ((insn >> 15) & 0x1u) != 0;
        const uint32_t rs = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uintptr_t addr = strip_a64_tbi(read_gpr_or_sp(jit, rn));

        if (!is_64) {
            uint64_t exp = (read_gpr_or_zr(jit, rs) & 0xFFFFFFFFull) |
                           ((read_gpr_or_zr(jit, (rs + 1) & 31) & 0xFFFFFFFFull) << 32);
            uint64_t des = (read_gpr_or_zr(jit, rt) & 0xFFFFFFFFull) |
                           ((read_gpr_or_zr(jit, (rt + 1) & 31) & 0xFFFFFFFFull) << 32);
            uint64_t old = 0;
            with_exclusive_monitor_serialization(monitor, processor_id, addr, 8, [&]() {
                old = do_cas<uint64_t>(reinterpret_cast<uint64_t*>(addr), exp, des,
                                       order_from_ar(L, o0));
            });
            write_gpr_or_zr(jit, rs, old & 0xFFFFFFFFull);
            write_gpr_or_zr(jit, (rs + 1) & 31, old >> 32);
            return true;
        }
        unsigned __int128 exp = static_cast<unsigned __int128>(read_gpr_or_zr(jit, rs)) |
                                (static_cast<unsigned __int128>(read_gpr_or_zr(jit, (rs + 1) & 31)) << 64);
        unsigned __int128 des = static_cast<unsigned __int128>(read_gpr_or_zr(jit, rt)) |
                                (static_cast<unsigned __int128>(read_gpr_or_zr(jit, (rt + 1) & 31)) << 64);
        int mem_order = (L && o0) ? __ATOMIC_ACQ_REL
                                  : (L ? __ATOMIC_ACQUIRE : (o0 ? __ATOMIC_RELEASE : __ATOMIC_RELAXED));
        with_exclusive_monitor_serialization(monitor, processor_id, addr, 16, [&]() {
            __atomic_compare_exchange_n(reinterpret_cast<unsigned __int128*>(addr), &exp, des,
                                        false, mem_order, __ATOMIC_RELAXED);
        });
        write_gpr_or_zr(jit, rs, static_cast<uint64_t>(exp));
        write_gpr_or_zr(jit, (rs + 1) & 31, static_cast<uint64_t>(exp >> 64));
        return true;
    }

    return false;
}

}  // namespace

bool execute_a64_interpreter_fallback(Dynarmic::A64::Jit& jit,
                                      uint64_t pc,
                                      size_t num_instructions,
                                      size_t processor_id,
                                      Dynarmic::ExclusiveMonitor* monitor) {
    for (size_t i = 0; i < num_instructions; ++i) {
        const uint64_t cur_pc = pc + i * 4u;
        uint32_t insn = 0;
        std::memcpy(&insn, reinterpret_cast<const void*>(strip_a64_tbi(cur_pc)), sizeof(insn));
        if (!decode_and_exec_single(jit, insn, processor_id, monitor)) {
            std::fprintf(stderr,
                         "[Artlet][ARM64] Unsupported AArch64 instruction 0x%08x at PC=0x%llx\n",
                         insn, static_cast<unsigned long long>(cur_pc));
            return false;
        }
    }
    jit.SetPC(pc + num_instructions * 4u);
    return true;
}

}  // namespace artlet::guest::translate
