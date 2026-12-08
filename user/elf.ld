ENTRY(_start)

PHDRS {
  code PT_LOAD FLAGS(5);
  data PT_LOAD FLAGS(6);
}

SECTIONS {
  . = 0x100000000000;
  .text : { *(.text.start) *(.text .text.*) } :code
  .rodata : { *(.rodata .rodata.*) } :code
  /* Advance the location counter even when .data is empty and only .bss exists. */
  . = ALIGN(4096);
  .data : { *(.data .data.*) } :data
  .bss : { *(.bss .bss.*) *(COMMON) } :data
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
