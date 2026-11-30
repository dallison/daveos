//
// EL0 fork demo: child prints and exits 7; parent waitpids and exits 0.
// FORK=200, WAITPID=201 (DaveOS-local); WRITE=4, EXIT=12, GETPID=86.
//

  .text
  .global _start
  .type _start, @function
_start:
  movz x16, #200               // DAVEOS_SYS_FORK
  svc #0
  cbz x0, child

  // Parent: x0 = child pid. Wait for that child; status at [sp].
  sub sp, sp, #16
  str x0, [sp, #0]             // save child pid
  mov x1, sp
  add x1, x1, #8               // &status
  movz x2, #0                  // options
  movz x16, #201               // DAVEOS_SYS_WAITPID
  svc #0
  cmp x0, #0
  b.lt fail
  ldr w2, [sp, #8]
  cmp w2, #7
  b.ne fail

  adr x1, parent_msg
  movz x2, #17                 // strlen("parent reaped ok\n")
  movz x0, #1
  movz x16, #4                 // DAVE_SYS_WRITE
  svc #0

  movz x0, #0
  movz x16, #12                // DAVE_SYS_EXIT
  svc #0

fail:
  movz x0, #1
  movz x16, #12
  svc #0
1:
  wfe
  b 1b

child:
  movz x16, #86                // DAVE_SYS_GETPID
  svc #0
  // Ignore pid value; just prove GETPID works for the child.

  adr x1, child_msg
  movz x2, #16                 // strlen("child from fork\n")
  movz x0, #1
  movz x16, #4
  svc #0

  movz x0, #7
  movz x16, #12
  svc #0
2:
  wfe
  b 2b

  .align 3
child_msg:
  .ascii "child from fork\n"
parent_msg:
  .ascii "parent reaped ok\n"
