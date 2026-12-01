/*
 * Linker script for C user programs linked with libcdaveos.
 * RX then RW below USER_SIGTRAMP (0x88000000) — 128 MiB ELF window.
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
  tls  PT_TLS  FLAGS(4);
}

MEMORY
{
  urx (rx) : ORIGIN = 0x80000000, LENGTH = 0x04000000
  urw (rw) : ORIGIN = 0x84000000, LENGTH = 0x04000000
}

SECTIONS
{
  .text : {
    KEEP(*(.text*))
    *(.rodata*)
  } > urx :text

  .data : {
    *(.data*)
    *(.got*)
    KEEP(*(.preinit_array*))
    KEEP(*(.init_array*))
    KEEP(*(.fini_array*))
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

  /DISCARD/ : { *(.eh_frame* .comment .note*) }
}
