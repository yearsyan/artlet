// A Mach-O reference loop for timing. The rewriter tests copy this buffer to
// non-executable memory. Only the reference loop is called as a host function.
.text
.p2align 4
.globl _test_loop
_test_loop:
    mov x1, #7
Lloop:
    add x1, x1, x0
    eor x1, x1, x1, ror #13
    subs x0, x0, #1
    b.ne Lloop
    mov x0, x1
    ret

.globl _test_pc
_test_pc:
    stp x29, x30, [sp, #-16]!
    mov x16, #19
    mov x17, #23
    ldr q0, Ldata
    adr x3, Lsub
    blr x3
    bl Ladd
    ldp x29, x30, [sp], #16
    ret
Lsub:
    umov x0, v0.d[1]
    cmp x0, #13
    ret
Ladd:
    b.ne Lbad
    tbz w0, #0, Lbad
    cbz x0, Lbad
    add x0, x16, x17
    ret
Lbad:
    brk #1
.p2align 4
Ldata:
    .quad 11, 13

.globl _test_syscall
_test_syscall:
    mov x8, x0
    cmp x0, x0
    mov x16, #7
    mov x17, #11
    svc #0
    b.ne Lbad
    add x9, x16, x17
    cmp x9, #18
    b.ne Lbad
    ret

.globl _test_tls
_test_tls:
    mrs x0, TPIDR_EL0
    ret

.globl _test_indirect
_test_indirect:
    br x0

// Exercise both cold and published targets. The callee sees all guest
// registers, even those the dispatcher uses for its own lookup.
.globl _test_register_edges
_test_register_edges:
    stp x29, x30, [sp, #-16]!
    mov x0, #0
    adr x14, Ltail
    adr x15, Lfinish
    adr x16, Linc
    adr x17, Linc
    mov x9, #73
    fmov d2, x9
    cmp x0, x0
    blr x16
    blr x17
    adr x30, Linc
    blr x30
Lafter_blr:
    br x14
Linc:
    add x0, x0, #1
    ret
Ltail:
    ret x15
Lfinish:
    b.ne Lbad
    adr x10, Lafter_blr
    cmp x30, x10
    b.ne Lbad
    fmov x10, d2
    cmp x9, x10
    b.ne Lbad
    cmp x16, x17
    b.ne Lbad
    ldp x29, x30, [sp], #16
    ret

.globl _test_pac
_test_pac:
    paciasp
    mov x0, #123
    .long 0xd65f0bff // retaa

.globl _test_pac_hints
_test_pac_hints:
    mov x9, x30
    mov x17, x30
    mov x16, #123
    pacia1716
    paciaz
    b 1f
1:  autia1716
    autiaz
    cmp x17, x9
    ccmp x30, x9, #0, eq
    b.ne 2f
    pacib1716
    pacibz
    b 3f
3:  autib1716
    autibz
    cmp x17, x9
    ccmp x30, x9, #0, eq
2:  cset x0, eq
    mov x30, x9
    ret

.globl _test_xpaclri
_test_xpaclri:
    mov x9, x30
    paciasp
    xpaclri
    cmp x9, x30
    cset x0, eq
    mov x30, x9
    ret

// Compilers may outline part of a compare/exchange into a helper. Calls and
// returns between LDXR and STXR must eventually preserve the reservation.
.globl _test_exclusive
_test_exclusive:
    stp x29, x30, [sp, #-16]!
    mov w11, #100
Lretry:
    bl Lload
    stlxr w10, x9, [x0]
    cbz w10, Ldone
    subs w11, w11, #1
    b.ne Lretry
    b Lbad
Lload:
    ldxr x9, [x0]
    add x9, x9, #1
    ret
Ldone:
    clrex
    mov x0, x9
    ldp x29, x30, [sp], #16
    ret

.globl _test_pair
_test_pair:
    mov x15, x0
    mov x19, #123
    .long 0xa9bf4df2 // stp x18, x19, [x15, #-16]!
    mov x19, #0
    .long 0xa8c14df2 // ldp x18, x19, [x15], #16
    mov x0, x19
    ret

.globl _test_platform
_test_platform:
    mov x9, #3
    .long 0x52804032 // mov w18,#513
    .long 0x91004a52 // add x18,x18,#18
    .long 0xb4000072 // cbz x18, +12
    .long 0xb5000052 // cbnz x18, +8
    brk #0
    .long 0xaa1203e0 // mov x0,x18
    add x0,x0,x9
    ret

.globl _test_trap
_test_trap:
    svc #1
    ret

// @CriticalNative 10-arg sum: w0..w7 plus 2 AAPCS64 8-byte stack slots at [sp], [sp, #8].
.globl _test_critical_sum10
_test_critical_sum10:
    add w0, w0, w1
    add w0, w0, w2
    add w0, w0, w3
    add w0, w0, w4
    add w0, w0, w5
    add w0, w0, w6
    add w0, w0, w7
    ldr w9, [sp]
    ldr w10, [sp, #8]
    add w0, w0, w9
    add w0, w0, w10
    ret

// Simulates AArch64 TLSDESC call sequence: x0=&slot, x1=slot[0], returns tpidr_el0 + offset.
.globl _test_tlsdesc_call
_test_tlsdesc_call:
    stp x29, x30, [sp, #-16]!
    blr x1
    mrs x1, TPIDR_EL0
    add x0, x1, x0
    ldp x29, x30, [sp], #16
    ret

.globl _test_end
_test_end:
    nop
