#pragma once

#include <cstddef>
#include <cstdint>

namespace Dynarmic {
class ExclusiveMonitor;
namespace A64 {
class Jit;
}
}  // namespace Dynarmic

namespace artlet::guest::translate {

// Executes AArch64 instructions not natively JIT-compiled by Dynarmic v6.7.0 (specifically
// ARMv8.1 LSE atomic memory instructions: LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN,
// SWP, CAS, CASP, plus ARMv8.3/8.5 hint-space BTI/PAC/XPACLRI NOPs).
// Serializes LSE writes with Dynarmic's ExclusiveMonitor so concurrent LDXR/STXR threads cannot
// observe ABA across LSE writes, and advances `jit.SetPC(pc + num_instructions * 4)`.
// Returns false if an unsupported/unrecognized instruction is encountered.
bool execute_a64_interpreter_fallback(Dynarmic::A64::Jit& jit,
                                      uint64_t pc,
                                      size_t num_instructions,
                                      size_t processor_id,
                                      Dynarmic::ExclusiveMonitor* monitor);

}  // namespace artlet::guest::translate
