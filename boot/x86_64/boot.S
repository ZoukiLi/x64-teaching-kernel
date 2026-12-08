# GRUB 从 Multiboot 入口交接给启动核。准备好 64 位环境后交给 AM。
.section .multiboot,"a"
.align 4
.set MULTIBOOT_HEADER_MAGIC, 0x1badb002
.set MULTIBOOT_HEADER_FLAGS, 0x10003
am_multiboot_header:
    .long MULTIBOOT_HEADER_MAGIC, MULTIBOOT_HEADER_FLAGS
    .long -(MULTIBOOT_HEADER_MAGIC + MULTIBOOT_HEADER_FLAGS)
    .long am_multiboot_header, am_image_start, am_image_load_end, am_kernel_end, am_start32

.section .text.boot,"ax"
.code32
.global am_start32
am_start32:
    cli
    cld
    mov %eax, %edi                  # Multiboot magic
    mov %ebx, %esi                  # Multiboot info physical address
    mov $boot_stack_top, %esp
    lgdt boot_gdtr

    # Multiboot hands off in 32-bit protected mode. Enable PAE, paging, long mode and NX.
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
    ljmp $0x08, $am_start64

.code64
am_start64:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    lea boot_stack_top(%rip), %rsp
    call am_boot
1:  cli
    hlt
    jmp 1b

.section .rodata.boot,"a"
.align 8
boot_gdt:
    .quad 0, 0x00af9a000000ffff, 0x00cf92000000ffff
boot_gdtr:
    .word . - boot_gdt - 1
    .long boot_gdt

.section .data.boot,"aw"
.align 4096
.global am_boot_pml4
am_boot_pml4:
    .quad boot_pdpt + 3
    .zero 4088
boot_pdpt:
    .quad boot_pds + 3, boot_pds + 4096 + 3, boot_pds + 8192 + 3, boot_pds + 12288 + 3
    .zero 4064
boot_pds:
    # Supervisor-only identity map for RAM and low MMIO, using 2 MiB pages.
    .set region, 0
    .rept 2048
        .quad region | 0x83
        .set region, region + 0x200000
    .endr

.section .bss.boot,"aw",@nobits
.align 16
boot_stack:
    .skip 16384
boot_stack_top:

.section .note.GNU-stack,"",@progbits
