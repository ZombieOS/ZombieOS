/* Each TLS operation borrows pages, including while its network worker is
 * suspended. Return to the caller's stack before erasing and freeing them. */
.equ TLS_STACK_BYTES, 524288
.section .bss
.balign 8
.local zos_tls_stack
zos_tls_stack: .quad 0
.local zos_tls_saved_sp
zos_tls_saved_sp: .quad 0
.local zos_tls_failure
zos_tls_failure: .long 0

.section .text
.macro on_tls_stack name, failure
.globl zos_tls_\name
.type zos_tls_\name,@function
zos_tls_\name:
    /* A suspended worker still owns its stack and panic recovery state. */
    cmpq $0,zos_tls_saved_sp(%rip)
    je .Lenter\@
    movl $\failure,%eax
    ret
.Lenter\@:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    sub $8,%rsp                 /* SysV: align caller stack before calls. */
    mov %rsp,zos_tls_saved_sp(%rip)
    movl $\failure,zos_tls_failure(%rip)
    mov %rdi,%r12
    mov %rsi,%r13
    mov $TLS_STACK_BYTES,%edi
    call zos_desktop_alloc
    test %rax,%rax
    je .Lno_stack
    mov %rax,zos_tls_stack(%rip)
    lea TLS_STACK_BYTES(%rax),%rsp
    mov %r12,%rdi
    mov %r13,%rsi
    call zos_tls_\name\()_impl
    jmp .Lwipe_stack
.size zos_tls_\name,.-zos_tls_\name
.endm
on_tls_stack open, 0
on_tls_stack open_bundle, 0
on_tls_stack open_host, 0
on_tls_stack write, -1
on_tls_stack read, -1
on_tls_stack close, 0

.globl zos_tls_abort
.type zos_tls_abort,@function
zos_tls_abort:
    mov zos_tls_stack(%rip),%rsp
    add $TLS_STACK_BYTES,%rsp
    call zos_tls_wipe_impl
    mov zos_tls_failure(%rip),%eax
.Lwipe_stack:
    mov zos_tls_saved_sp(%rip),%rsp
    mov %eax,%r12d
    mov zos_tls_stack(%rip),%rdi
    mov $(TLS_STACK_BYTES/8),%ecx
    xor %eax,%eax
    cld
    rep stosq
    mov zos_tls_stack(%rip),%rdi
    call zos_desktop_free
    movq $0,zos_tls_stack(%rip)
    mov %r12d,%eax
    jmp .Lrestore
.Lno_stack:
    /* Fixed-size clears of the client's global state need no TLS stack.
     * In particular, closing under memory pressure must still erase keys. */
    call zos_tls_wipe_impl
    mov zos_tls_failure(%rip),%eax
.Lrestore:
    movq $0,zos_tls_saved_sp(%rip)
    add $8,%rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret
.size zos_tls_abort,.-zos_tls_abort
.section .note.GNU-stack,"",@progbits
