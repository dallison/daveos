//
// EL0 pipe demo: parent writes a message; child reads it and prints.
// PIPE=84, FORK=200, WAITPID=201, CLOSE=3, WRITE=4, READ=5, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #32

  // pipe(&fds) — fds at [sp]
  mov x0, sp
  mov x1, xzr                  // pipe2 flags
  movz x8, #59                // DAVE_SYS_PIPE
  svc #0
  cmp x0, #0
  b.ne fail

  ldr w19, [sp, #0]            // read fd
  ldr w20, [sp, #4]            // write fd

  movz x0, #17                 // SIGCHLD (clone as fork)
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  movz x8, #220               // DAVEOS_SYS_FORK
  svc #0
  cbz x0, child

  // Parent: close read end, write message, close write end, wait.
  mov x0, x19
  movz x8, #57                 // DAVE_SYS_CLOSE
  svc #0

  adr x1, payload
  movz x2, #10                 // strlen("pipe hello")
  mov x0, x20
  movz x8, #64                 // DAVE_SYS_WRITE
  svc #0
  cmp x0, #10
  b.ne fail

  mov x0, x20
  movz x8, #57
  svc #0

  movz x0, #0                  // wait any child
  add x1, sp, #16              // &status
  movz x2, #0                  // options (must not leave write length in x2)
  mov x3, xzr                  // rusage (wait4)
  movz x8, #260               // DAVEOS_SYS_WAITPID
  svc #0
  cmp x0, #0
  b.lt fail
  ldr w2, [sp, #16]
  cmp w2, #0
  b.ne fail

  adr x1, ok_msg
  movz x2, #8                  // strlen("pipe ok\n")
  movz x0, #1
  movz x8, #64
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

child:
  // Child: close write end, read payload, write to stdout.
  mov x0, x20
  movz x8, #57
  svc #0

  add x1, sp, #16              // buffer
  movz x2, #16
  mov x0, x19
  movz x8, #63                 // DAVE_SYS_READ
  svc #0
  cmp x0, #10
  b.ne child_fail
  mov x21, x0

  movz x0, #1
  add x1, sp, #16
  mov x2, x21
  movz x8, #64
  svc #0

  // Expect EOF on next read after parent closed write end.
  mov x0, x19
  add x1, sp, #16
  movz x2, #1
  movz x8, #63
  svc #0
  cmp x0, #0
  b.ne child_fail

  mov x0, x19
  movz x8, #57
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

child_fail:
  movz x0, #1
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
payload:
  .ascii "pipe hello"
ok_msg:
  .ascii "pipe ok\n"
