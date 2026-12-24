// Darwin arm64 ABI. No generated instruction uses the platform register x18.
// The guest uses a 16-byte-aligned stack; exits preserve a 128-byte red zone below SP.
#include "dispatch.h"

.text
.p2align 4
.globl _artlet_a64_enter
.private_extern _artlet_a64_enter
_artlet_a64_enter:
    // x0 = Arguments*, x1 = translated body, x2 = saved SP slot, x3 = guest return marker.
    sub sp, sp, #176
    stp x29, x30, [sp]
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mrs x9, fpcr
    mrs x10, fpsr
    stp x9, x10, [sp, #160]
    mov x9, sp
    str x9, [x2]

    mov x16, x1
    // Spills are already widened to AAPCS64 slots. Copy only live words,
    // with padding above the last argument to keep SP 16-byte aligned.
    ldp x9, x10, [x0, #128]
    cbz x10, Lregisters
    add x11, x10, #1
    and x11, x11, #-2
    sub sp, sp, x11, lsl #3
    mov x11, sp
Lcopy_args:
    ldr x12, [x9], #8
    str x12, [x11], #8
    sub x10, x10, #1
    cbnz x10, Lcopy_args
Lregisters:
    mov x30, x3
    ldp d0, d1, [x0, #64]
    ldp d2, d3, [x0, #80]
    ldp d4, d5, [x0, #96]
    ldp d6, d7, [x0, #112]
    ldp x6, x7, [x0, #48]
    ldp x4, x5, [x0, #32]
    ldp x2, x3, [x0, #16]
    ldp x0, x1, [x0]
    mov x29, #0
    br x16

// x16 = Edge. The invocation pins every block reachable from this index.
// Check the full guest PC before loading the host entry. Do not change NZCV
// or touch the exclusive monitor between an outlined load and store.
.macro probe_target pc, node, tmp, miss
    // A hot translated loop can stay in the dispatch cache indefinitely.
    // Only the C++ resolver runs guest handlers, with all registers saved.
    mrs \tmp, tpidrro_el0
    ubfx \tmp, \tmp, #ARTLET_A64_HINT_SHIFT, #ARTLET_A64_HINT_BITS
    adrp \node, _artlet_a64_signal_hints@PAGE
    add \node, \node, _artlet_a64_signal_hints@PAGEOFF
    ldr \tmp, [\node, \tmp, lsl #3]
    cbnz \tmp, \miss
    eor \tmp, \pc, \pc, lsr #ARTLET_A64_INDEX_BITS
    ubfx \tmp, \tmp, #2, #ARTLET_A64_INDEX_BITS
    ldr \node, [x16, #24]
    add \node, \node, \tmp, lsl #3
    ldar \node, [\node]
1:
    cbz \node, \miss
    ldr \tmp, [\node]
    eor \tmp, \tmp, \pc
    cbz \tmp, 2f
    add \node, \node, #16
    ldar \node, [\node]
    b 1b
2:
    ldr x17, [\node, #8]
.endm

// Each register has an eight-byte entry. x16 and x17 were spilled by the
// edge prefix. The virtual x18 is available only in the full resolver.
.p2align 4
.globl _artlet_a64_indirect
.private_extern _artlet_a64_indirect
_artlet_a64_indirect:
    .irp reg, x0,x1,x2,x3,x4,x5,x6,x7,x8,x9,x10,x11,x12,x13,x14,x15
    mov x17, \reg
    b Lindirect
    .endr
    ldr x17, [sp]
    b Lindirect
    ldr x17, [sp, #8]
    b Lindirect
    b _artlet_a64_exit
    nop
    .irp reg, x19,x20,x21,x22,x23,x24,x25,x26,x27,x28,x29,x30
    mov x17, \reg
    b Lindirect
    .endr
Lindirect:
    stp x14, x15, [sp, #-16]!
    probe_target x17, x15, x14, Lindirect_miss
    // BLR writes LR only after reading its source (including BLR x30).
    // A miss must leave the original LR available to the full resolver.
    ldr w14, [x16, #12]
    tbz w14, #21, 3f
    ldr x30, [x16]
    add x30, x30, #4
3:
    ldp x14, x15, [sp], #16
    br x17
Lindirect_miss:
    ldp x14, x15, [sp], #16
    b _artlet_a64_exit

.p2align 4
.globl _artlet_a64_return
.private_extern _artlet_a64_return
_artlet_a64_return:
    str x15, [sp, #-16]!
    probe_target x30, x17, x15, Lmiss
    ldr x15, [sp], #16
    br x17
Lmiss:
    ldr x15, [sp], #16

.globl _artlet_a64_exit
.private_extern _artlet_a64_exit
_artlet_a64_exit:
    // Generated exit has pushed guest x16/x17, then put its Edge in x16.
    // Save all guest state before using the Darwin C ABI, including LR and NZCV.
    sub sp, sp, #816
    str xzr, [sp, #800]
Lexit_common:
    str xzr, [sp, #808]
    stp x0, x1, [sp]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    mov x1, x16
    ldr x16, [sp, #816]
    ldr x17, [sp, #824]
    stp x16, x17, [sp, #128]
    stp xzr, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    stp x30, xzr, [sp, #240]
    stp q0, q1, [sp, #288]
    stp q2, q3, [sp, #320]
    stp q4, q5, [sp, #352]
    stp q6, q7, [sp, #384]
    stp q8, q9, [sp, #416]
    stp q10, q11, [sp, #448]
    stp q12, q13, [sp, #480]
    stp q14, q15, [sp, #512]
    stp q16, q17, [sp, #544]
    stp q18, q19, [sp, #576]
    stp q20, q21, [sp, #608]
    stp q22, q23, [sp, #640]
    stp q24, q25, [sp, #672]
    stp q26, q27, [sp, #704]
    stp q28, q29, [sp, #736]
    stp q30, q31, [sp, #768]
    mrs x9, nzcv
    mrs x10, fpcr
    mrs x11, fpsr
    stp x9, x10, [sp, #256]
    str x11, [sp, #272]
    mov x0, sp
    bl _artlet_a64_resolve
    cbz x0, Lreturn
    mov x16, x0
    // Most resolutions leave the floating-point environment unchanged.
    // A host call or a signal handler may change either side of the comparison.
    ldp x9, x10, [sp, #256]
    ldr x11, [sp, #272]
    mrs x12, fpcr
    mrs x13, fpsr
    cmp x12, x10
    b.eq 1f
    msr fpcr, x10
1:
    cmp x13, x11
    b.eq 2f
    msr fpsr, x11
2:
    msr nzcv, x9
    ldp q0, q1, [sp, #288]
    ldp q2, q3, [sp, #320]
    ldp q4, q5, [sp, #352]
    ldp q6, q7, [sp, #384]
    ldp q8, q9, [sp, #416]
    ldp q10, q11, [sp, #448]
    ldp q12, q13, [sp, #480]
    ldp q14, q15, [sp, #512]
    ldp q16, q17, [sp, #544]
    ldp q18, q19, [sp, #576]
    ldp q20, q21, [sp, #608]
    ldp q22, q23, [sp, #640]
    ldp q24, q25, [sp, #672]
    ldp q26, q27, [sp, #704]
    ldp q28, q29, [sp, #736]
    ldp q30, q31, [sp, #768]
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldr x19, [sp, #152]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldp x30, x17, [sp, #240]
    cbz x17, Lnormal
    // longjmp restores SP. Both IP registers are caller-clobbered.
    mov sp, x17
    stp xzr, xzr, [sp, #-144]!
    br x16
Lnormal:
    ldr x17, [sp, #128]
    str x17, [sp, #816]
    ldr x17, [sp, #136]
    str x17, [sp, #824]
    add sp, sp, #816
    br x16 // resume prefix restores x16/x17 before executing guest code

Lreturn:
    ldr x16, [sp, #280]
    ldr x0, [sp]
    ldr x1, [sp, #288]
    mov sp, x16
    ldp x29, x30, [sp]
    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x9, x10, [sp, #160]
    msr fpcr, x9
    msr fpsr, x10
    add sp, sp, #176
    ret

.p2align 4
.globl _artlet_a64_exit_unaligned
.private_extern _artlet_a64_exit_unaligned
_artlet_a64_exit_unaligned:
    // Re-entered from the SIGBUS alignment handler after sigreturn with sp aligned
    // below the 128-byte guest red zone and x16 = UnalignedTrap* {x16, x17, sp, edge}.
    ldr x17, [x16]
    str x17, [sp]
    ldr x17, [x16, #8]
    str x17, [sp, #8]
    ldr x16, [x16, #24]
    b _artlet_a64_exit

.p2align 4
.globl _artlet_a64_return_unaligned
.private_extern _artlet_a64_return_unaligned
_artlet_a64_return_unaligned:
    // Fast path for unaligned-SP returns: sp has been aligned down by pad and
    // guest x16/x17 saved at [sp, #0..15]; x16 = RetStubMeta* {slot(+0), edge(+8), handler(+16), pad(+24)}.
    // Keep NZCV intact so outlined LDXR..RET..STXR sequences preserve their exclusive reservation.
    ldr x17, [x16]
    ldar x17, [x17]
    cbz x17, Lret_unaligned_miss
    str x15, [sp, #-16]!
    ldr x15, [x17]
    eor x15, x15, x30
    cbnz x15, Lret_unaligned_miss_pop
    ldr x17, [x17, #8]
    ldr x15, [sp], #16
    br x17
Lret_unaligned_miss_pop:
    ldr x15, [sp], #16
Lret_unaligned_miss:
    sub sp, sp, #816
    ldr w17, [x16, #24]
    str x17, [sp, #800]
    ldr x16, [x16, #8]
    b Lexit_common

.p2align 4
.globl _artlet_a64_native
.private_extern _artlet_a64_native
_artlet_a64_native:
    // A generated ART entry provides x16 = binding and x15 = NativeCall.
    sub sp, sp, #160
    stp x29, x30, [sp, #144]
    stp xzr, xzr, [sp, #128]
    stp x0, x1, [sp]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp d0, d1, [sp, #64]
    stp d2, d3, [sp, #80]
    stp d4, d5, [sp, #96]
    stp d6, d7, [sp, #112]
    mov x0, x16
    mov x1, sp
    add x2, sp, #160
    blr x15
    fmov d0, x1
    ldp x29, x30, [sp, #144]
    add sp, sp, #160
    ret

// Same register convention on both ABIs, but caller spills require repacking.
.p2align 4
.globl _artlet_a64_host
.private_extern _artlet_a64_host
_artlet_a64_host:
    sub sp, sp, #64
    stp x29, x30, [sp, #32]
    stp x2, x3, [sp]
    stp x4, x5, [sp, #16]
    str x19, [sp, #48]
    mov x19, x0
    mov x16, x1
    ldp q0, q1, [x19, #288]
    ldp q2, q3, [x19, #320]
    ldp q4, q5, [x19, #352]
    ldp q6, q7, [x19, #384]
    ldp x0, x1, [x19]
    ldp x2, x3, [x19, #16]
    ldp x4, x5, [x19, #32]
    ldp x6, x7, [x19, #48]
    ldr x8, [x19, #64]
    blr x16
    stp x0, x1, [x19]
    stp q0, q1, [x19, #288]
    ldr x19, [sp, #48]
    ldp x29, x30, [sp, #32]
    add sp, sp, #64
    ret
