//
// EL0 VFS demo: open ramfs "msg", read, write to fd 1 (console), close.
// OPEN=2, CLOSE=3, WRITE=4, READ=5, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  movn x0, #99                 // AT_FDCWD (-100)
  adr x1, msg_name
  movz x2, #0                  // O_RDONLY
  movz x3, #0                  // mode
  movz x8, #56                 // DAVE_SYS_OPEN
  svc #0
  cmp x0, #0
  b.lt fail
  mov x19, x0                  // fd

  // read into stack buffer
  sub sp, sp, #32
  mov x0, x19
  mov x1, sp
  movz x2, #32
  movz x8, #63                 // DAVE_SYS_READ
  svc #0
  cmp x0, #0
  b.le fail
  mov x20, x0                  // nread

  // write buffer to stdout (fd 1)
  movz x0, #1
  mov x1, sp
  mov x2, x20
  movz x8, #64                 // DAVE_SYS_WRITE
  svc #0
  cmp x0, x20
  b.ne fail

  mov x0, x19
  movz x8, #57                 // DAVE_SYS_CLOSE
  svc #0
  cmp x0, #0
  b.ne fail

  adr x1, ok_msg
  movz x2, #6                  // strlen("fs ok\n")
  movz x0, #1
  movz x8, #64
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

fail:
  movz x0, #1
  movz x8, #94
  svc #0
1:
  wfe
  b 1b

  .align 3
msg_name:
  .asciz "msg"
ok_msg:
  .ascii "fs ok\n"
