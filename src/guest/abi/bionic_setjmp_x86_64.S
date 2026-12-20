# Bionic x86_64 88-byte jmp_buf / sigjmp_buf implementation.
#
# Layout inside 88 bytes (11 * 8 bytes, bytes [0..87], never touches >= 88):
#   0(%rdi):  rbx
#   8(%rdi):  rbp
#  16(%rdi):  r12
#  24(%rdi):  r13
#  32(%rdi):  r14
#  40(%rdi):  r15
#  48(%rdi):  rsp (caller's rsp after return)
#  56(%rdi):  rip (caller's return address)
#  64(%rdi):  save_sigmask flag (0 or 1)
#  72(%rdi):  saved 64-bit Linux kernel sigset_t
#  80(%rdi):  reserved (0)

.text
.align 16

.globl artlet_bionic_setjmp
.type artlet_bionic_setjmp, @function
artlet_bionic_setjmp:
    movl $1, %esi
    jmp artlet_bionic_sigsetjmp
.size artlet_bionic_setjmp, .-artlet_bionic_setjmp

.globl artlet_bionic__setjmp
.type artlet_bionic__setjmp, @function
artlet_bionic__setjmp:
    xorl %esi, %esi
    jmp artlet_bionic_sigsetjmp
.size artlet_bionic__setjmp, .-artlet_bionic__setjmp

.globl artlet_bionic_sigsetjmp
.type artlet_bionic_sigsetjmp, @function
artlet_bionic_sigsetjmp:
    movq %rbx,  0(%rdi)
    movq %rbp,  8(%rdi)
    movq %r12, 16(%rdi)
    movq %r13, 24(%rdi)
    movq %r14, 32(%rdi)
    movq %r15, 40(%rdi)
    leaq 8(%rsp), %rax
    movq %rax, 48(%rdi)
    movq (%rsp), %rax
    movq %rax, 56(%rdi)
    movq $0, 80(%rdi)

    testl %esi, %esi
    jz .Lno_save_sigmask

    movq $1, 64(%rdi)
    movq $0, 72(%rdi)
    # Direct Linux x86_64 rt_sigprocmask(SIG_BLOCK=0, NULL, &env[72], 8).
    # Syscall clobbers only %rax, %rcx, %r11.
    movq %rdi, %r8
    movl $14, %eax          # SYS_rt_sigprocmask
    xorl %edi, %edi         # SIG_BLOCK (ignored when set == NULL)
    xorl %esi, %esi         # set = NULL
    leaq 72(%r8), %rdx      # oldset = &env[72]
    movl $8, %r10d          # sigsetsize = 8 bytes
    syscall
    xorl %eax, %eax
    ret

.Lno_save_sigmask:
    movq $0, 64(%rdi)
    movq $0, 72(%rdi)
    xorl %eax, %eax
    ret
.size artlet_bionic_sigsetjmp, .-artlet_bionic_sigsetjmp

.globl artlet_bionic_longjmp
.type artlet_bionic_longjmp, @function
artlet_bionic_longjmp:
    jmp artlet_bionic_siglongjmp
.size artlet_bionic_longjmp, .-artlet_bionic_longjmp

.globl artlet_bionic__longjmp
.type artlet_bionic__longjmp, @function
artlet_bionic__longjmp:
    jmp artlet_bionic_siglongjmp
.size artlet_bionic__longjmp, .-artlet_bionic__longjmp

.globl artlet_bionic_siglongjmp
.type artlet_bionic_siglongjmp, @function
artlet_bionic_siglongjmp:
    movq %rdi, %r8
    movl $1, %r9d
    testl %esi, %esi
    cmovnel %esi, %r9d

    cmpq $0, 64(%r8)
    je .Lno_restore_sigmask

    # Direct Linux x86_64 rt_sigprocmask(SIG_SETMASK=2, &env[72], NULL, 8).
    movl $14, %eax          # SYS_rt_sigprocmask
    movl $2, %edi           # SIG_SETMASK
    leaq 72(%r8), %rsi      # set = &env[72]
    xorl %edx, %edx         # oldset = NULL
    movl $8, %r10d          # sigsetsize = 8 bytes
    syscall

.Lno_restore_sigmask:
    movq  0(%r8), %rbx
    movq  8(%r8), %rbp
    movq 16(%r8), %r12
    movq 24(%r8), %r13
    movq 32(%r8), %r14
    movq 40(%r8), %r15
    movq 48(%r8), %rsp
    movl %r9d, %eax
    jmpq *56(%r8)
.size artlet_bionic_siglongjmp, .-artlet_bionic_siglongjmp

.section .note.GNU-stack,"",@progbits
