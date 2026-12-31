ENTRY(zos_user_start)
PHDRS {
  text PT_LOAD FLAGS(5);
  ro   PT_LOAD FLAGS(4);
  data PT_LOAD FLAGS(6);
  stack PT_GNU_STACK FLAGS(6);
}
SECTIONS {
  . = 0x400000;
  .text : { *(.text.zsharp_kernel_main) *(.text*) } :text
  .rodata ALIGN(4096) : { *(.rodata*) } :ro
  .data ALIGN(4096) : { *(.data*) } :data
  .bss : { *(.bss*) *(COMMON) } :data
  ASSERT(. <= 0x410000, "user probe exceeds the bootstrap ELF mapping window")
  /DISCARD/ : { *(.note*) *(.comment*) *(.eh_frame*) }
}
