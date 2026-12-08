ENTRY(am_start32)

PHDRS {
  code PT_LOAD FLAGS(5);
  data PT_LOAD FLAGS(6);
}

SECTIONS {
  . = 0x100000;
  am_image_start = .;
  .boot : { KEEP(*(.multiboot)) *(.text.boot) } :code
  .text ALIGN(4096) : { *(.text .text.*) } :code
  .rodata ALIGN(4096) : { *(.rodata .rodata.*) } :code
  .data ALIGN(4096) : { *(.data .data.*) } :data
  am_image_load_end = .;
  .bss ALIGN(4096) (NOLOAD) : { *(.bss .bss.*) *(COMMON) } :data
  am_kernel_end = ALIGN(4096);
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
