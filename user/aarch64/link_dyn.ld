/*
 * Linker script for dynamically linked C user programs (DT_NEEDED).
 * Same fixed layout as link_libc.ld, plus DYNAMIC / reloc / GOT.
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
  tls  PT_TLS  FLAGS(4);
  dynamic PT_DYNAMIC FLAGS(6);
}

MEMORY
{
  /* 64 MiB RX + 64 MiB RW under USER_SIGTRAMP (0x88000000). */
  urx (rx) : ORIGIN = 0x80000000, LENGTH = 0x04000000
  urw (rw) : ORIGIN = 0x84000000, LENGTH = 0x04000000
}

SECTIONS
{
  .text : {
    KEEP(*(.text*))
    *(.rodata*)
  } > urx :text

  .eh_frame : {
    KEEP(*(.eh_frame*))
  } > urx :text

  .gcc_except_table : {
    KEEP(*(.gcc_except_table*))
  } > urx :text

  .data : {
    *(.data*)
    KEEP(*(.preinit_array*))
    KEEP(*(.init_array*))
    KEEP(*(.fini_array*))
  } > urw :data

  .got : {
    *(.got .got.*)
    *(.got.plt)
  } > urw :data

  .dynamic : {
    *(.dynamic)
  } > urw :data :dynamic

  .dynsym : {
    *(.dynsym)
  } > urw :data

  .dynstr : {
    *(.dynstr)
  } > urw :data

  .hash : {
    *(.hash)
  } > urw :data

  .gnu.hash : {
    *(.gnu.hash)
  } > urw :data

  .rela.dyn : {
    *(.rela.dyn)
    *(.rela*)
  } > urw :data

  .tdata : {
    *(.tdata .tdata.*)
  } > urw :data :tls

  .tbss (NOLOAD) : {
    *(.tbss .tbss.*)
  } > urw :tls

  .bss (NOLOAD) : {
    *(.bss .bss.*)
    *(COMMON)
  } > urw :data

  /DISCARD/ : { *(.comment .note*) }
}
