//
// Linux-style static non-PIE test. Linked at 0x400000 (link_linux.ld) with
// Linux syscall numbers in x8:
//   write(1, msg, 16) from a .data string, then a store/load to .data,
//   then exit_group(7). Any failure exits 99.
//

  .set MSG_LEN, 16
  .set LINUX_WRITE, 64
  .set LINUX_EXIT_GROUP, 94

  .text
  .global _start
  .type _start, @function
_start:
  // Writable .data counter round trip (exercises the RW PT_LOAD at 0x4xxxxx).
  adrp x3, counter
  add  x3, x3, :lo12:counter
  movz w4, #5
  str  w4, [x3]
  ldr  w5, [x3]
  cmp  w5, #5
  b.ne fail

  // write(1, msg, MSG_LEN): the kernel copies from a low user address.
  movz x0, #1
  adrp x1, msg
  add  x1, x1, :lo12:msg
  movz x2, #MSG_LEN
  movz x8, #LINUX_WRITE
  svc  #0
  cmp  x0, #MSG_LEN
  b.ne fail

  movz x0, #7
  movz x8, #LINUX_EXIT_GROUP
  svc  #0

fail:
  movz x0, #99
  movz x8, #LINUX_EXIT_GROUP
  svc  #0

  .data
  .balign 8
counter:
  .word 0
msg:
  .ascii "linux static ok\n"
