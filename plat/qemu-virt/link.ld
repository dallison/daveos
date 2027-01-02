/*
 * DaveOS higher-half kernel for QEMU virt.
 *
 * Linked at KERNEL_VA_BASE+0x40000000. tools/elf_phys_load.py rewrites
 * PT_LOAD p_paddr and e_entry to physical addresses for QEMU -kernel.
 *
 * MEMORY LENGTH is only the kernel image/BSS window (not total RAM).
 * BOARD_FDT_FALLBACK_PHYS is the first byte past this window. Raise both
 * together. PMM uses PhysMem (FDT / daveos.ram_mb=) up to BOARD_RAM_MAP_MAX.
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  rodata PT_LOAD FLAGS(4); /* PF_R */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

MEMORY
{
  ram (rwx) : ORIGIN = 0xffffff8040000000, LENGTH = 0x0c000000
}

SECTIONS
{
  . = ALIGN(4096);
  _text_start = .;
  .text : {
    KEEP(*(.text.boot))
    KEEP(*(.text.vectors))
    *(.text*)
  } > ram :text
  . = ALIGN(4096);
  _text_end = .;

  _rodata_start = .;
  .rodata : {
    *(.rodata* .rodata.user_elf* .davecc_stacktrace)
  } > ram :rodata
  . = ALIGN(4096);
  _rodata_end = .;

  _data_start = .;
  .data : {
    *(.got .got.plt .data* .preinit_array* .init_array* .fini_array*)
  } > ram :data

  .bss : {
    *(.bss* COMMON)
  } > ram :data

  . = ALIGN(4096);
  _end = .;

  /DISCARD/ : { *(.comment .note .note.* .eh_frame* .gcc_except_table* .debug_line*) }
}
