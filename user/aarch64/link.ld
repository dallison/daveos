/*
 * User-process linker script: load at USER_CODE_BASE (0x80000000).
 * Stack is provided by the kernel at USER_STACK_TOP (0x100000000), growable.
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
}

MEMORY
{
  user (rx) : ORIGIN = 0x80000000, LENGTH = 0x00010000
}

SECTIONS
{
  .text : {
    KEEP(*(.text*))
    *(.rodata*)
  } > user :text

  /DISCARD/ : { *(.eh_frame* .comment .note* .bss* COMMON) }
}
