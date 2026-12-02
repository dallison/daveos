/*
 * Linux-style static non-PIE link: ET_EXEC at 0x400000, the address Linux
 * uses for static binaries. Not USER_CODE_BASE. The kernel accepts any
 * ET_EXEC from USER_VA_MIN (0x10000) up to USER_ELF_END (0x88000000).
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

MEMORY
{
  lxtext (rx) : ORIGIN = 0x400000, LENGTH = 0x1000
  lxdata (rw) : ORIGIN = 0x401000, LENGTH = 0x1000
}

SECTIONS
{
  .text : {
    KEEP(*(.text*))
    *(.rodata*)
  } > lxtext :text

  .data : {
    *(.data*)
  } > lxdata :data

  /DISCARD/ : { *(.eh_frame* .comment .note* .bss* COMMON) }
}
