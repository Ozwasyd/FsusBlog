ENTRY(_start)
SECTIONS {
  .bss 0x10000 (NOLOAD) : { *(.bss*) *(COMMON) }
  .rom 0xf0000 : { *(.boot) *(.text*) *(.rodata*) *(.data*) }
  .reset 0xffff0 : { *(.reset) }
  /DISCARD/ : { *(.note*) *(.eh_frame*) *(.comment) *(.init_array*) }
}
