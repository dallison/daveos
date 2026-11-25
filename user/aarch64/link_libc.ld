/*
 * Linker script for C user programs linked with libcdaveos.
 * RX in the first page; RW/TLS start on the next page so ElfLoader
 * map_page flags do not collide. Stay below USER_SIGTRAMP (0x8000f000).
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
  urx (rx) : ORIGIN = 0x80000000, LENGTH = 0x1000
  urw (rw) : ORIGIN = 0x80001000, LENGTH = 0xe000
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
