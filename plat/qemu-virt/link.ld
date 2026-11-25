/*
 * DaveOS linker script for QEMU's `virt` machine.
 *
 * RAM starts at 0x40000000. QEMU's -kernel loader honors PT_LOAD and zeros
 * the BSS portion of each segment (memsz > filesz).
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

MEMORY
{
  ram (rwx) : ORIGIN = 0x40000000, LENGTH = 0x08000000
}

SECTIONS
{
  .text : {
    KEEP(*(.text.boot))
    KEEP(*(.text.vectors))
    *(.text* .rodata* .rodata.user_elf* .davecc_stacktrace .eh_frame*
      .gcc_except_table)
  } > ram :text

  .data : {
    *(.got .got.plt .data* .preinit_array* .init_array* .fini_array*)
  } > ram :data

  .bss : {
    *(.bss* COMMON)
  } > ram :data

  . = ALIGN(16);
  _end = .;

  /DISCARD/ : { *(.comment .note .note.*) }
}
