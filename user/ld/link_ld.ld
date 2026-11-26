/*
 * Fixed-address ELF interpreter. Linked as ET_EXEC at USER_DSO_BASE so
 * early entry needs no PIC/GOT before self-reloc (there is none).
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5);
  data PT_LOAD FLAGS(6);
}

MEMORY
{
  urx (rx) : ORIGIN = 0x90000000, LENGTH = 0x00080000
  urw (rw) : ORIGIN = 0x90080000, LENGTH = 0x00080000
}

SECTIONS
{
  .text : {
    KEEP(*(.text*))
    *(.rodata*)
  } > urx :text

  .data : {
    *(.data*)
    *(.got .got.*)
  } > urw :data

  .bss (NOLOAD) : {
    *(.bss .bss.*)
    *(COMMON)
  } > urw :data

  /DISCARD/ : { *(.eh_frame* .comment .note* .dynamic* .dynsym* .dynstr*
                   .rela* .hash* .gnu.hash*) }
}
