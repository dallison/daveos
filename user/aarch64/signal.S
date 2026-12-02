//
// EL0 signal demo: parent kills the child with SIGTERM; waitpid sees WTERMSIG 15.
// FORK=200, WAITPID=201, KILL=204, YIELD=23, WRITE=4, EXIT=12, GETPID=86.
// SIGTERM=15, expected status = 143.
//

  .text
  .global _start
  .type _start, @function
_start:
  movz x0, #17                 // SIGCHLD (clone as fork)
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  movz x8, #220               // DAVEOS_SYS_FORK
  svc #0
  cbz x0, child

  // Parent: x0 = child pid.
  mov x19, x0
  mov x0, x19
  movz x1, #15                 // DAVEOS_SIGTERM
  movz x8, #129               // DAVEOS_SYS_KILL
  svc #0
  cmp x0, #0
  b.ne fail

  sub sp, sp, #16
  mov x0, x19
  mov x1, sp
  add x1, x1, #8               // &status
  movz x2, #0                  // options
  mov x3, xzr                  // rusage (wait4)
  movz x8, #260               // DAVEOS_SYS_WAITPID
  svc #0
  cmp x0, #0
  b.lt fail
  ldr w2, [sp, #8]
  cmp w2, #15                  // killed by SIGTERM: wait status is 15
  b.ne fail

  adr x1, ok_msg
  movz x2, #10                 // strlen("signal ok\n")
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

child:
  // Spin yielding until killed.
2:
  movz x8, #124                // DAVE_SYS_THREAD_YIELD
  svc #0
  b 2b

  .align 3
ok_msg:
  .ascii "signal ok\n"
