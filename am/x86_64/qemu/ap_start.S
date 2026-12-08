# 内核通过 AM 唤醒其他 CPU。每个 AP 从低端内存中的副本进入，不再经过 GRUB。
.section .rodata.ap,"a"
.set ap_phys, 0x8000
.global am_ap_start, am_ap_end
.code16
am_ap_start:
    cli
    cld
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    lgdtl ap_phys + (ap_gdtr - am_ap_start)
    mov %cr0, %eax
    or $1, %eax
    mov %eax, %cr0
    ljmpl $0x18, $ap_phys + (ap_protected - am_ap_start)

.code32
ap_protected:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov %cr4, %eax
    or $0x20, %eax
    mov %eax, %cr4
    mov $am_boot_pml4, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x900, %eax
    wrmsr
    mov %cr0, %eax
    or $0x80010001, %eax
    mov %eax, %cr0
    ljmp $0x08, $ap_phys + (ap_long - am_ap_start)

.code64
ap_long:
    movabs $am_pending_ap_stack, %rax
    mov (%rax), %rsp
    movabs $am_ap_entry, %rax
    call *%rax
2:  cli
    hlt
    jmp 2b

.align 8
ap_gdt:
    .quad 0, 0x00af9a000000ffff, 0x00cf92000000ffff, 0x00cf9a000000ffff
ap_gdtr:
    .word . - ap_gdt - 1
    .long ap_phys + (ap_gdt - am_ap_start)
am_ap_end:

.section .note.GNU-stack,"",@progbits
