.text
.code64
.altmacro
.macro exception number
am_exception_\number:
    .if \number != 8 && \number != 10 && \number != 11 && \number != 12 && \number != 13 && \number != 14 && \number != 17 && \number != 21 && \number != 29 && \number != 30
        pushq $0
    .endif
    pushq $\number
    jmp am_trap_entry
.endm
.set vector, 0
.rept 32
    exception %vector
    .set vector, vector + 1
.endr

.macro interrupt name, number
.global \name
\name:
    pushq $0
    pushq $\number
    jmp am_trap_entry
.endm

interrupt am_syscall_entry, 0x80
interrupt am_yield_entry, 0x81
interrupt am_timer_entry, 0x40
interrupt am_rendezvous_entry, 0x41
interrupt am_serial_entry, 0x44
interrupt am_net_irq_entry, 0x45
interrupt am_net_work_entry, 0x46
interrupt am_spurious_entry, 0xff

am_trap_entry:
    cld
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rbp
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    mov %rsp, %rdi
    and $-16, %rsp
    call am_trap_dispatch
    mov %rax, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    add $16, %rsp
    iretq

.section .rodata,"a"
.align 8
.global am_exception_vectors
am_exception_vectors:
.macro vector_address number
    .quad am_exception_\number
.endm
.set vector, 0
.rept 32
    vector_address %vector
    .set vector, vector + 1
.endr

.section .note.GNU-stack,"",@progbits
