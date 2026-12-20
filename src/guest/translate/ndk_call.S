// Fixed-arity AAPCS64 scalar/pointer NDK calls to x86_64 SysV. Both ABIs
// allocate the first eight scalar FP arguments separately. Stack slots here
// are GP arguments 6..14. No structs, variadics or callback PCs pass through.
.text
.globl artlet_ndk_call
.hidden artlet_ndk_call
.type artlet_ndk_call,@function
artlet_ndk_call:
    .cfi_startproc
    mov %rdi, %r11
    mov %rsi, %r10
    sub $72, %rsp
    .cfi_adjust_cfa_offset 72
    movdqu 48(%r10), %xmm0
    movdqu 64(%r10), %xmm1
    movdqu 80(%r10), %xmm2
    movdqu 96(%r10), %xmm3
    movdqu %xmm0, 0(%rsp)
    movdqu %xmm1, 16(%rsp)
    movdqu %xmm2, 32(%rsp)
    movdqu %xmm3, 48(%rsp)
    mov 112(%r10), %rax
    mov %rax, 64(%rsp)
    movq 0(%rdx), %xmm0
    movq 8(%rdx), %xmm1
    movq 16(%rdx), %xmm2
    movq 24(%rdx), %xmm3
    movq 32(%rdx), %xmm4
    movq 40(%rdx), %xmm5
    movq 48(%rdx), %xmm6
    movq 56(%rdx), %xmm7
    mov 0(%r10), %rdi
    mov 8(%r10), %rsi
    mov 16(%r10), %rdx
    mov 24(%r10), %rcx
    mov 32(%r10), %r8
    mov 40(%r10), %r9
    call *%r11
    movq %xmm0, %rdx
    add $72, %rsp
    .cfi_adjust_cfa_offset -72
    ret
    .cfi_endproc
.size artlet_ndk_call, .-artlet_ndk_call
.section .note.GNU-stack,"",@progbits
