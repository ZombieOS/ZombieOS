/* The published INT 80h ABI uses RAX for the service/result and RDI for
 * its scalar argument. No user pointer crosses this boundary. */
.text
.global zos_user_enter
.type zos_user_enter,@function
zos_user_enter:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp, zos_user_kernel_rsp(%rip)
    mov %rdi, %cr3
    pushq $0x53                      /* user data */
    pushq %rdx                       /* exclusive end of the user stack */
    pushq $2                         /* IF=0, IOPL=0, DF=0 */
    pushq $0x4b                      /* user code */
    pushq %rsi                       /* ELF e_entry */
    xorl %eax,%eax
    xorl %ebx,%ebx
    xorl %ecx,%ecx
    xorl %edx,%edx
    xorl %esi,%esi
    xorl %edi,%edi
    xorl %ebp,%ebp
    xorl %r8d,%r8d
    xorl %r9d,%r9d
    xorl %r10d,%r10d
    xorl %r11d,%r11d
    xorl %r12d,%r12d
    xorl %r13d,%r13d
    xorl %r14d,%r14d
    xorl %r15d,%r15d
    iretq

.global zos_user_service
zos_user_service:
    /* The interrupt gate has already selected the supervisor RSP0. */
    cmpq $0x4b, 8(%rsp)
    jne .Lkernel_fault
    incq zos_user_calls(%rip)
    cmpq $8, zos_user_calls(%rip)
    ja .Lfailed
    cmpq $1, %rax
    je .Lversion
    testq %rax, %rax
    jz .Lexit
    incq zos_user_denials(%rip)
    movq $-1, %rax
    iretq
.Lversion:
    incq zos_user_queries(%rip)
    movl $1, %eax
    iretq
.Lexit:
    mov %rdi,%rax
    jmp .Lresume

.global zos_user_fault_error
zos_user_fault_error:
    /* Error precedes RIP and CS on these CPU exception frames. */
    addq $8,%rsp
.global zos_user_fault_plain
zos_user_fault_plain:
    cmpq $0x4b, 8(%rsp)
    jne .Lkernel_fault
.Lfailed:
    movq $-1,%rax
.Lresume:
    mov zos_user_old_cr3(%rip),%rcx
    mov %rcx,%cr3
    mov zos_user_kernel_rsp(%rip),%rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret
.Lkernel_fault:
    cli
    cld
    andq $-16,%rsp
    call zos_user_kernel_fault
    ud2
.section .note.GNU-stack,"",@progbits
