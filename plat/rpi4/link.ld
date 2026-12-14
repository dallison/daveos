/*
 * DaveOS higher-half kernel for Raspberry Pi 4.
 *
 * Linked at KERNEL_VA_BASE+0x80000. tools/elf_phys_load.py rewrites
 * PT_LOAD p_paddr and e_entry to physical addresses for U-Boot bootelf.
 *
 * MEMORY LENGTH is the kernel image/BSS window (not total RAM).
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

MEMORY
{
  ram (rwx) : ORIGIN = 0xffffff8000080000, LENGTH = 0x0c000000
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
