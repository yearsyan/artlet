#include "guest/rewriter/code.hpp"

#include <capstone/capstone.h>
#if CS_API_MAJOR != 5
#error "Artlet requires Capstone 5 with AArch64 support"
#endif
#include <algorithm>
#include <cstring>
#include <sstream>

namespace artlet::guest::a64 {
namespace {

uint64_t sign_extend(uint32_t value, unsigned bits) {
    const uint64_t sign = 1ull << (bits - 1);
    return (uint64_t(value) ^ sign) - sign;
}

void quad(Code& code, uint64_t value) {
    code.push_back(uint32_t(value));
    code.push_back(uint32_t(value >> 32));
}

// Preserve a 128-byte (0x80) red zone below guest SP across exits and spills.
constexpr uint32_t kPushIp = 0xa9b747f0u; // stp x16, x17, [sp, #-144]!
constexpr uint32_t kPopIp  = 0xa8c947f0u; // ldp x16, x17, [sp], #144

// A direct link patches the leading B or, for distant blocks, the aligned
// gateway address after Edge. The descriptor and spill instructions stay fixed.
void edge(Code& out, uintptr_t pc, Exit kind, uint32_t insn = 0, uintptr_t targets = 0) {
    if ((out.size() & 1u) == 0) out.push_back(0xd503201f); // align Edge
    out.push_back(0x14000001); // b .+4
    out.push_back(kPushIp);
    out.push_back(0x10000070); // adr x16, .+12
    out.push_back(0x580000d1); // ldr x17, .+24
    out.push_back(0xd61f0220); // br x17
    quad(out, pc);
    out.push_back(uint32_t(kind));
    out.push_back(insn);
    if (!targets) {
        quad(out, reinterpret_cast<uintptr_t>(&artlet_a64_exit));
        return;
    }
    // Keep the four-instruction spill prefix unchanged for unaligned SP recovery.
    const unsigned rn = (insn >> 5) & 31;
    const auto gateway = insn == 0xd65f03c0 ? reinterpret_cast<uintptr_t>(&artlet_a64_return)
                                            : reinterpret_cast<uintptr_t>(artlet_a64_indirect[rn]);
    quad(out, gateway);
    quad(out, targets);
}

// Immediate fields make many otherwise identical prologue, address and
// JNI table loads miss the exact-word cache. Only accept complete integer
// encodings with no PC dependence or use of Darwin's reserved x18. Leave
// aliases with writeback, exceptional forms and other classes to Capstone.
bool simple_integer(uint32_t op) {
    const unsigned rd = op & 31, rn = (op >> 5) & 31;
    if (rd == 18) return false;
    if ((op & 0x1f800000) == 0x12800000) { // MOVN/Z/K, valid opc and halfword
        return ((op >> 29) & 3) != 1 && ((op >> 31) || !(op & (1u << 22)));
    }
    if (rn == 18) return false;
    if ((op & 0x1f800000) == 0x11000000 ||  // ADD/SUB[S] immediate
        (op & 0x3f800000) == 0x39000000)    // STR/LDR[B/H] unsigned immediate
        return true;
    if ((op & 0x7f800000) == 0x29000000) { // STP/LDP W/X signed offset
        const unsigned rt2 = (op >> 10) & 31;
        return rt2 != 18 && (rt2 != rd || !(op & (1u << 22)));
    }
    if ((op & 0x1f000000) == 0x0a000000) { // logical shifted register incl. MOV
        return ((op >> 16) & 31) != 18 && ((op >> 31) || !(op & (1u << 15)));
    }
    return false;
}

bool touches_platform_register(const cs_insn& decoded) {
    const auto& operands = decoded.detail->arm64;
    const auto reserved = [](unsigned reg) {
        return reg == ARM64_REG_X18 || reg == ARM64_REG_W18;
    };
    for (unsigned i = 0; i < operands.op_count; ++i) {
        const auto& op = operands.operands[i];
        if (op.type == ARM64_OP_REG && reserved(op.reg)) return true;
        if (op.type == ARM64_OP_MEM && (reserved(op.mem.base) || reserved(op.mem.index))) return true;
    }
    return false;
}

// Darwin keeps the invocation in a pthread slot verified during initialization.
// These instructions do not change flags or touch the floating-point registers.
void load_thread_state(Code& out, unsigned rt, unsigned slot) {
    const uint32_t dst = (rt << 5) | rt;
    out.push_back(kReadThreadBase | rt);
    out.push_back(0x927df000u | dst); // and Xt, Xt, #-8
    out.push_back(0xf9400000u | (slot << 10) | dst); // ldr Xt, [Xt, #slot*8]
}

void swap_platform_register(Code& out, uintptr_t pc, Exit kind, unsigned scratch, unsigned slot) {
    if (slot >= kThreadSlotLimit) {
        edge(out, pc, kind, scratch);
        if (kind == Exit::Borrow) out.push_back(kPopIp);
        return;
    }
    // Keep the IP spill outside the red zone. Restore SP before executing the
    // rewritten instruction, which may itself use or update SP.
    if ((out.size() & 1u) == 0) out.push_back(0xd503201f);
    out.push_back(kPushIp);
    load_thread_state(out, 16, slot);
    const bool borrow = kind == Exit::Borrow;
    out.push_back((borrow ? 0xf9000e00u : 0xf9000a00u) | scratch); // str Xs, [x16, #24/16]
    out.push_back((borrow ? 0xf9400a00u : 0xf9400e00u) | scratch); // ldr Xs, [x16, #16/24]
    out.push_back(kSkipRegisterEdge);
    quad(out, pc);
    out.push_back(uint32_t(kind));
    out.push_back(scratch);
    quad(out, 0); // same resume offset as an unaligned Borrow edge
    out.push_back(kPopIp);
}

// Older NDK compilers allocated x18 as a temporary. Borrow a free GPR for
// one instruction. Decode the candidate again so a field that happens to be
// 18 in an immediate, shift, or SIMD register is never changed accidentally.
bool virtualize_x18(csh handle, const cs_insn& original, uintptr_t pc, uint32_t op, Code& out,
                    unsigned thread_slot) {
    constexpr unsigned fields[] = {0, 5, 10, 16};
    unsigned scratch = 9;
    for (; scratch <= 15; ++scratch) {
        bool used = false;
        for (unsigned shift : fields) used |= ((op >> shift) & 31) == scratch;
        if (!used) break;
    }
    auto rename = [scratch](arm64_reg r) {
        if (r == ARM64_REG_X18) return arm64_reg(ARM64_REG_X0 + scratch);
        if (r == ARM64_REG_W18) return arm64_reg(ARM64_REG_W0 + scratch);
        return r;
    };
    auto matches = [&](const cs_insn& candidate) {
        const auto& a = original.detail->arm64;
        const auto& b = candidate.detail->arm64;
        if (candidate.id != original.id || a.op_count != b.op_count || a.cc != b.cc ||
            a.update_flags != b.update_flags || a.writeback != b.writeback ||
            a.post_index != b.post_index || touches_platform_register(candidate)) return false;
        for (unsigned i = 0; i < a.op_count; ++i) {
            const auto& x = a.operands[i];
            const auto& y = b.operands[i];
            if (x.type != y.type || x.access != y.access || x.ext != y.ext ||
                x.shift.type != y.shift.type || x.shift.value != y.shift.value ||
                x.vector_index != y.vector_index || x.vas != y.vas) return false;
            switch (x.type) {
                case ARM64_OP_REG:
                    if (rename(x.reg) != y.reg) return false;
                    break;
                case ARM64_OP_MEM:
                    if (rename(x.mem.base) != y.mem.base || rename(x.mem.index) != y.mem.index ||
                        x.mem.disp != y.mem.disp) return false;
                    break;
                case ARM64_OP_IMM:
                case ARM64_OP_CIMM:
                    if (x.imm != y.imm) return false;
                    break;
                case ARM64_OP_REG_MRS:
                case ARM64_OP_REG_MSR:
                    if (x.reg != y.reg) return false;
                    break;
                default:
                    return false;
            }
        }
        return true;
    };
    for (unsigned mask = 1; mask < 16; ++mask) {
        uint32_t rewritten = op;
        for (unsigned i = 0; i < 4; ++i) {
            if (!(mask & (1u << i))) continue;
            if (((op >> fields[i]) & 31) != 18) { rewritten = op; break; }
            rewritten ^= (18 ^ scratch) << fields[i];
        }
        if (rewritten == op) continue;
        cs_insn* check = nullptr;
        if (!cs_disasm(handle, reinterpret_cast<uint8_t*>(&rewritten), 4, pc, 1, &check)) continue;
        const bool valid = matches(*check);
        cs_free(check, 1);
        if (!valid) continue;
        swap_platform_register(out, pc, Exit::Borrow, scratch, thread_slot);
        out.push_back(rewritten);
        swap_platform_register(out, pc, Exit::Release, scratch, thread_slot);
        return true;
    }
    return false;
}

bool is_non_sp_write_to_sp(uint32_t op) {
    // ADD/SUB [W]SP, Xn/Wn, #imm (S=0, Rd=SP, Rn!=SP).
    return (op & 0x3f80001fu) == 0x1100001fu && ((op >> 5) & 31u) != 31u;
}

bool is_mov_sp_from_gpr(uint32_t op) {
    // ADD [W]SP, Xn/Wn, #0 (S=0, Rd=SP, Rn!=SP, Rn!=x18), i.e. `mov sp, xN`.
    if ((op & 0x7ffffc1fu) != 0x1100001fu) return false;
    const unsigned rn = (op >> 5) & 31u;
    return rn != 31u && rn != 18u;
}

bool is_sp_independent_reg_op(uint32_t op) {
    if (op == 0xd503201fu) return true; // NOP
    if ((op & 0x1f800000u) == 0x12800000u) { // MOVN/MOVZ/MOVK
        return ((op >> 29) & 3u) != 1u && ((op >> 31) || !(op & (1u << 22)));
    }
    if ((op & 0x1f000000u) == 0x0a000000u) { // Logical (shifted register), incl. MOV
        return (op >> 31) || !(op & (1u << 15));
    }
    if ((op & 0x1f800000u) == 0x12000000u) { // Logical (immediate): Rd=31 is SP when S=0
        const unsigned rd = op & 31u;
        const unsigned n = (op >> 22) & 1u;
        const unsigned imms = (op >> 10) & 0x3fu;
        if (rd == 31u || (!(op >> 31) && n)) return false;
        const unsigned comb = (n << 6) | (~imms & 0x3fu);
        if (comb < 2u) return false;
        const unsigned len = 31u - static_cast<unsigned>(__builtin_clz(comb));
        const unsigned mask = (1u << len) - 1u;
        return (imms & mask) != mask;
    }
    if ((op & 0x1f800000u) == 0x11000000u) { // ADD/SUB[S] (immediate)
        const unsigned rd = op & 31u;
        const unsigned rn = (op >> 5) & 31u;
        return rn != 31u && (rd != 31u || (op & (1u << 29)));
    }
    if ((op & 0x1f200000u) == 0x0b000000u) { // ADD/SUB[S] (shifted register)
        return ((op >> 22) & 3u) != 3u && ((op >> 31) || !(op & (1u << 15)));
    }
    if ((op & 0x1f000000u) == 0x10000000u) { // ADR / ADRP
        return true;
    }
    return false;
}

// Some anti-hook inline syscall stubs pivot SP via `mov sp, xN` right before
// `svc #0` and unconditionally overwrite SP right after. On real AArch64
// hardware `svc #0` uses SP_EL1 and never reads SP_EL0, whereas the rewriter
// spills x16/x17 onto guest SP on Exit::Syscall. Guard such a dead-before-SVC
// `mov sp, xN` with `cbz xN, .+8` so a null pivot keeps the caller's valid
// stack while every non-null pivot (including legitimate stack allocations or
// restorations) still executes verbatim.
bool is_dead_sp_pivot_before_svc(const uint8_t* bytes, size_t available, uint32_t op,
                                 size_t& lookahead_bytes) {
    if (!is_mov_sp_from_gpr(op)) return false;
    constexpr size_t kMaxPreSvc = 16;
    constexpr size_t kMaxPostSvc = 4;
    const size_t max_words = available / 4;
    auto read_word = [&](size_t index) -> uint32_t {
        uint32_t w = 0;
        std::memcpy(&w, bytes + index * 4, sizeof(w));
        return w;
    };
    for (size_t idx = 1; idx < max_words && idx <= kMaxPreSvc + 1; ++idx) {
        const uint32_t w = read_word(idx);
        if (w == 0xd4000001u) { // SVC #0
            for (size_t post = 1; post <= kMaxPostSvc + 1 && idx + post < max_words; ++post) {
                const uint32_t after = read_word(idx + post);
                if (is_non_sp_write_to_sp(after)) {
                    lookahead_bytes = (idx + post + 1) * 4;
                    return true;
                }
                if (!is_sp_independent_reg_op(after)) return false;
            }
            return false;
        }
        if (!is_sp_independent_reg_op(w)) return false;
    }
    return false;
}

bool special(const cs_insn& decoded) {
    for (unsigned i = 0; i < decoded.detail->groups_count; ++i) {
        auto group = decoded.detail->groups[i];
        if (group >= CS_GRP_JUMP && group <= CS_GRP_BRANCH_RELATIVE) return true;
    }
    return false;
}
} // namespace

void constant(Code& out, unsigned reg, uint64_t value) {
    out.push_back(0xd2800000u | ((value & 0xffff) << 5) | reg);
    for (unsigned i = 1; i < 4; ++i) {
        const uint32_t part = (value >> (16 * i)) & 0xffff;
        if (part) out.push_back(0xf2800000u | (i << 21) | (part << 5) | reg);
    }
}

Decoder::Decoder() {
    if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &handle_) == CS_ERR_OK) {
        cs_option(handle_, CS_OPT_DETAIL, CS_OPT_ON);
        decoded_ = cs_malloc(handle_);
    }
}

Decoder::~Decoder() {
    if (decoded_) cs_free(decoded_, 1);
    if (handle_) cs_close(&handle_);
}

bool Decoder::translate(uintptr_t pc, size_t available, Code& out, std::string& error,
                        uintptr_t targets, size_t* guest_bytes, unsigned thread_slot) {
    if (!handle_ || !decoded_) {
        error = "arm64 decoder unavailable";
        return false;
    }
    const uintptr_t start_pc = pc;
    uintptr_t max_guest_end = start_pc;
    auto finish = [&](uintptr_t end_pc) {
        if (guest_bytes) *guest_bytes = static_cast<size_t>(std::max(end_pc, max_guest_end) - start_pc);
        return true;
    };
    // The dispatcher enters at this prefix. Linked branches and the host entry
    // start at the following instruction with x16/x17 already in place.
    out.push_back(kPopIp);
    auto* decoded = decoded_;
    for (unsigned i = 0; i < 128 && available >= 4; ++i, pc += 4, available -= 4) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(pc);
        uint32_t op;
        std::memcpy(&op, bytes, sizeof(op));
        auto fail = [&](const char* why) {
            std::ostringstream s;
            s << why << " (AArch64 0x" << std::hex << op << " at guest PC 0x" << pc << ")";
            error = s.str();
            return false;
        };
        // Reuse only instructions previously validated for verbatim copying.
        // All PC-relative operations, guest x18 uses and dispatch exits bypass
        // insertion. Hash collisions are misses, never partial matches.
        uint32_t& cached = passthrough_[(op * 0x9e3779b1u) >> 16];
        if (op && cached == op) {
            out.push_back(op);
            continue;
        }
        // Decode the complete immediate branch encodings directly. Only
        // compare/test branches have an Rt operand. Recompute targets per PC.
        if ((op & 0x7c000000) == 0x14000000) { // B or BL
            if (op >> 31) constant(out, 30, pc + 4);
            edge(out, pc + (sign_extend(op & 0x03ffffff, 26) << 2), Exit::Direct);
            return finish(pc + 4);
        }
        const bool test = (op & 0x7e000000) == 0x36000000;
        const bool cond = (op & 0xff000010) == 0x54000000;
        if (cond || (op & 0x7e000000) == 0x34000000 || test) {
            // B.cond, CBZ/CBNZ, TBZ/TBNZ keep their original flags/registers.
            const unsigned bits = test ? 14 : 19;
            const uint32_t mask = (1u << bits) - 1;
            const auto target = pc + (sign_extend((op >> 5) & mask, bits) << 2);
            if (!cond && (op & 31) == 18) {
                edge(out, pc, Exit::Test, op);
                return finish(pc + 4);
            }
            const auto index = out.size();
            out.push_back(0);
            edge(out, pc + 4, Exit::Direct);
            out[index] = (op & ~(mask << 5)) | (uint32_t(out.size() - index) << 5);
            edge(out, target, Exit::Direct);
            return finish(pc + 4);
        }
        const auto branch = op & 0xfffffc1f;
        if (branch == 0xd61f0000 || branch == 0xd63f0000 || branch == 0xd65f0000) {
            if (((op >> 5) & 31) == 31) return fail("invalid register branch");
            edge(out, pc, branch == 0xd63f0000 ? Exit::Call : Exit::Branch, op,
                 ((op >> 5) & 31) == 18 ? 0 : targets);
            return finish(pc + 4);
        }
        if ((op & 0x1f000000) == 0x10000000) { // ADR / ADRP
            const uint64_t delta = sign_extend(((op >> 29) & 3) | ((op >> 3) & 0x1ffffc), 21);
            // ADRP always works in 4 KiB units, also on a 16 KiB host.
            const auto address = op >> 31 ? (pc & ~uintptr_t{4095}) + (delta << 12) : pc + delta;
            if ((op & 31) == 18) {
                edge(out, pc, Exit::Address);
                quad(out, address);
                return finish(pc + 4);
            }
            constant(out, op & 31, address);
            continue;
        }

        size_t lookahead_bytes = 0;
        if (is_dead_sp_pivot_before_svc(bytes, available, op, lookahead_bytes)) {
            const unsigned rn = (op >> 5) & 31u;
            out.push_back((op & 0x80000000u) | 0x34000040u | rn); // cbz Xn/Wn, .+8
            out.push_back(op);
            max_guest_end = std::max(max_guest_end, pc + lookahead_bytes);
            continue;
        }

        if (simple_integer(op)) {
            out.push_back(op);
            continue;
        }
        size_t remaining = available;
        uint64_t next = pc;
        if (!cs_disasm_iter(handle_, &bytes, &remaining, &next, decoded) || decoded->size != 4)
            return fail("unknown instruction");
        if (decoded->id == ARM64_INS_UDF) return fail("undefined instruction");
        for (unsigned j = 0; j < decoded->detail->groups_count; ++j) {
            const auto group = decoded->detail->groups[j];
            if (group >= ARM64_GRP_SVE && group <= ARM64_GRP_SMEI64)
                return fail("unsupported scalable vector state");
        }
        const bool platform = touches_platform_register(*decoded);
        // LR holds a guest PC and SP has its original value whenever a
        // guest instruction executes. Keep PAC signing and authentication
        // paired. RETAA/B must still return through checked guest dispatch.
        // Native stack diagnostics also use XPACLRI to read an unsigned
        // copy of a saved guest return address. LR is the guest LR here.
        switch (op) {
        case 0xd50320ff: // XPACLRI
        case 0xd503211f: case 0xd503215f: // PACIA1716, PACIB1716
        case 0xd503219f: case 0xd50321df: // AUTIA1716, AUTIB1716
        case 0xd503231f: case 0xd503235f: // PACIAZ, PACIBZ
        case 0xd503239f: case 0xd50323df: // AUTIAZ, AUTIBZ
        case 0xd503233f: case 0xd503237f: // PACIASP, PACIBSP
        case 0xd50323bf: case 0xd50323ff: // AUTIASP, AUTIBSP
            // x17 and its modifier x16 also hold guest values here.
            out.push_back(op);
            continue;
        }
        if (op == 0xd65f0bff || op == 0xd65f0fff) {
            out.push_back(op == 0xd65f0bff ? 0xd50323bf : 0xd50323ff);
            edge(out, pc, Exit::Branch, 0xd65f03c0, targets); // RET x30
            return finish(pc + 4);
        }
        if (op == 0xd4000001) { // Linux SVC #0 is never copied to the cache.
            edge(out, pc, Exit::Syscall);
            return finish(pc + 4);
        }
        const auto sysreg = op & 0xffffffe0;
        if (sysreg == 0xd53bd040) {
            // Read this invocation's Bionic TLS, never a translating thread's
            // address. Only the destination is dead, no SP or flag changes.
            const unsigned rt = op & 31;
            if (rt == 31) continue;
            if (rt != 18 && thread_slot < kThreadSlotLimit) {
                load_thread_state(out, rt, thread_slot);
                out.push_back(0xf9400000u | (rt << 5) | rt); // ldr Xt, [Xt] (guest thread pointer)
                continue;
            }
            edge(out, pc, Exit::ThreadPointer, op);
            return finish(pc + 4);
        }
        constexpr uint32_t kReadCtr = 0xd53b0020;    // MRS Xt, CTR_EL0
        constexpr uint32_t kReadDczid = 0xd53b00e0;  // MRS Xt, DCZID_EL0
        if (sysreg == kReadCtr || sysreg == kReadDczid) {
            // RES1=1, DIC=0 (guest must emit IC IVAU after self-modifying writes so the
            // rewriter invalidates translated blocks), IDC=1, CWG=4 (64B), ERG=4 (64B),
            // DminLine=4 (64B), L1Ip=PIPT (3), IminLine=4 (64B).
            constexpr uint64_t kCtrEl0 = 0x9444c004ull;
            // DZP=1, BS=4 (64B). The rewriter does not implement DC ZVA,
            // so guest memset routines must use their ordinary store path.
            constexpr uint64_t kDczidEl0 = 0x14;
            const uint64_t value = sysreg == kReadCtr ? kCtrEl0 : kDczidEl0;
            const unsigned rt = op & 31;
            if (rt == 18) {
                edge(out, pc, Exit::Address);
                quad(out, value);
                return finish(pc + 4);
            }
            if (rt != 31) constant(out, rt, value);
            continue;
        }
        if ((op & 0xffffffe0) == 0xd50b7520) { // IC IVAU, Xt
            edge(out, pc, Exit::IcacheInvalidate, op);
            return finish(pc + 4);
        }
        if ((op & 0xffffffe0) == 0xd50b7b20 || // DC CVAU, Xt
            (op & 0xffffffe0) == 0xd50b7a20 || // DC CVAC, Xt
            (op & 0xffffffe0) == 0xd50b7e20) { // DC CIVAC, Xt
            // Guest memory is never executed directly; data-cache cleans are no-ops here.
            continue;
        }
        if ((op & 0x3b000000) == 0x18000000) { // literal load / PRFM
            const unsigned rt = op & 31, opc = op >> 30;
            const bool vector = op & (1u << 26);
            if (!vector && opc == 3) continue; // advisory prefetch
            if (opc > 2) return fail("unsupported SIMD literal");
            auto addr = pc + (sign_extend((op >> 5) & 0x7ffff, 19) << 2);
            // A literal may point to mutable data. Load it at execution time.
            const uint32_t scalar[] = {0xb9400000, 0xf9400000, 0xb9800000};
            const uint32_t simd[] = {0xbd400000, 0xfd400000, 0x3dc00000};
            if (platform) {
                edge(out, pc, Exit::Borrow, 9);
                out.push_back(kPopIp);
                constant(out, 9, addr);
                out.push_back(scalar[opc] | (9 << 5) | 9);
                edge(out, pc, Exit::Release, 9);
                return finish(pc + 4);
            }
            if (vector) {
                // Destination v[rt] is dead before the load. Reserve 144 bytes on SP
                // (preserving the 128-byte red zone and protecting the spill slot from
                // async host signals), stash x16 via d[rt], and spill/reload through
                // GPR x16 so unaligned SP never triggers SIGBUS.
                out.push_back(0xd10243ffu);            // sub sp, sp, #144
                out.push_back(0x9e670200u | rt);       // fmov d<rt>, x16
                out.push_back(0x910003f0u);            // mov x16, sp
                out.push_back(0xfd000200u | rt);       // str d<rt>, [x16]
                constant(out, 16, addr);
                out.push_back(simd[opc] | (16u << 5) | rt);
                out.push_back(0x910003f0u);            // mov x16, sp
                out.push_back(0xf9400210u);            // ldr x16, [x16]
                out.push_back(0x910243ffu);            // add sp, sp, #144
                continue;
            }
            const bool spill = rt == 31;
            const unsigned base = spill ? 16 : rt;
            if (spill) out.push_back(kPushIp);
            constant(out, base, addr);
            out.push_back(scalar[opc] | (base << 5) | rt);
            if (spill) out.push_back(kPopIp);
            continue;
        }
        // BTI is a landing pad hint. Other system instructions, unhandled
        // control transfers (including authenticated branches), and exceptions
        // must not pass through just because they decode on the host.
        if ((op & 0xfffffc1f) == 0xd503241f) continue;
        // Guest wait loops recheck their condition after WFE. Use YIELD to
        // avoid blocking on an event register shared with the host thread.
        if (op == 0xd503205f) {
            out.push_back(0xd503203f);
            continue;
        }
        const bool barrier = decoded->id == ARM64_INS_CLREX ||
                             decoded->id == ARM64_INS_DMB || decoded->id == ARM64_INS_DSB ||
                             decoded->id == ARM64_INS_ISB;
        const bool flags = sysreg == 0xd53b4200 || sysreg == 0xd51b4200 ||
                           sysreg == 0xd53b4400 || sysreg == 0xd51b4400 ||
                           sysreg == 0xd53b4420 || sysreg == 0xd51b4420;
        // CNTVCT_EL0 and CNTFRQ_EL0 are readable from EL0 on Apple Silicon.
        const bool counter = sysreg == 0xd53be040 || sysreg == 0xd53be000;
        // EL0-safe hints: NOP, YIELD, SEV, SEVL, CSDB, SB.
        const bool hint = op == 0xd503201f || op == 0xd503203f ||
                          op == 0xd503209f || op == 0xd50320bf ||
                          op == 0xd503229f || op == 0xd50330ff;
        if (!hint && !barrier && !flags && !counter &&
            (special(*decoded) || (op & 0x1c000000) == 0x14000000)) {
            return fail("unsupported system instruction or control transfer");
        }
        if (platform) {
            if (!virtualize_x18(handle_, *decoded, pc, op, out, thread_slot))
                return fail("unsupported platform register operation");
            if (thread_slot < kThreadSlotLimit) continue;
            return finish(pc + 4);
        }
        cached = op;
        out.push_back(op);
    }
    edge(out, pc, Exit::Direct);
    return finish(pc);
}

} // namespace artlet::guest::a64
