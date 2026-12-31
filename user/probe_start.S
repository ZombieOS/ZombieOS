/* A process entry has an aligned stack and no return address. Verify the
 * loader's read-only constant, initialized data and multi-page zero-fill
 * in user mode, then call the ordinary Z# function with the SysV stack ABI. */
.section .text.zos_user_start,"ax",@progbits
.global zos_user_start
.type zos_user_start,@function
zos_user_start:
    mov init_value(%rip),%eax
    cmp reference_value(%rip),%eax
    jne .Lfailed
    lea buffer(%rip),%rdi
    mov $5000,%ecx
    xor %eax,%eax
    repe scasb
    jne .Lfailed
    movb $0x5a,buffer+4999(%rip)
    incl init_value(%rip)
#ifdef ZOS_TEST_CHROMIUM_COMPONENT
    call zos_chromium_component_test
    test %eax,%eax
    jne .Lfailed
#endif
    call zsharp_kernel_main
.Lfailed:
    mov $1,%edi
    xor %eax,%eax
    int $0x80
    ud2
.size zos_user_start,.-zos_user_start

/* Translate SysV (service, argument) to the guest trap ABI (RAX, RDI).
 * The service result in RAX is also the SysV return value. */
.section .text.zos_probe_syscall,"ax",@progbits
.global zos_probe_syscall
.type zos_probe_syscall,@function
zos_probe_syscall:
    mov %rdi,%rax
    mov %rsi,%rdi
    int $0x80
    ret
.size zos_probe_syscall,.-zos_probe_syscall

.section .rodata
reference_value: .long 0x13579bdf
.data
init_value: .long 0x13579bdf
.bss
buffer: .skip 5000
.section .note.GNU-stack,"",@progbits
