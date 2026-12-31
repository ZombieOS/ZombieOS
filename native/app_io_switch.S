/* Switch between the desktop and its one application network worker. Both
 * run on the same bootstrap CPU, using the x86-64 System V calling convention. */
.text
.globl zos_app_io_switch
.type zos_app_io_switch,@function
zos_app_io_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp,(%rdi)
    movq %rsi,%rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
.size zos_app_io_switch,.-zos_app_io_switch
.section .note.GNU-stack,"",@progbits
