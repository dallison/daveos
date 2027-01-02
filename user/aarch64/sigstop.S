//
// SIGSTOP / SIGCONT demo: parent stops the child, continues it, then SIGTERM.
// Expected waitpid status = 15 (killed by SIGTERM; WTERMSIG = 15).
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
  movz x8, #220                // FORK
  svc #0
  cmp x0, #0
  b.eq child
  b.lt fail

  // parent: x0 = child pid
  mov x19, x0
  bl pause_child_test          // Let the child enter its syscall loop on SMP.

  mov x0, x19
  movz x1, #19                  // SIGSTOP
  movz x8, #129
  svc #0
  cmp x0, #0
  b.ne fail

  bl pause_child_test          // Keep the child stopped across a timer tick.

  mov x0, x19
  movz x1, #18                  // SIGCONT
  movz x8, #129
  svc #0
  cmp x0, #0
  b.ne fail
  bl pause_child_test          // Allow a bad syscall result to reach exit.

  mov x0, x19
  movz x1, #15                  // SIGTERM
  movz x8, #129
  svc #0
  cmp x0, #0
  b.ne fail

  sub sp, sp, #16
  mov x0, x19
  mov x1, sp
  movz x2, #0                   // options
  mov x3, xzr                  // rusage (wait4)
  movz x8, #260                // WAITPID
  svc #0
  cmp x0, x19
  b.ne fail
  ldr w2, [sp]
  add sp, sp, #16
  cmp w2, #15
  b.ne fail

  adr x1, ok_msg
  movz x2, #11
  movz x0, #1
  movz x8, #64
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

child:
  // A remote stop racing SVC entry must not skip the call and return x0.
  mov x0, xzr
  movz x8, #172                // getpid must return a positive pid
  svc #0
  cmp x0, #0
  b.gt child

fail:
  movz x0, #1
  movz x8, #94
  svc #0
  b fail                       // Even exit can be skipped by a broken kernel.

pause_child_test:
  sub sp, sp, #16
  movz x0, #0x2d00
  movk x0, #0x131, lsl #16     // 20 ms
  stp xzr, x0, [sp]
  mov x0, sp
  mov x1, xzr
  movz x8, #4126               // THREAD_SLEEP
  svc #0
  add sp, sp, #16
  ret

  .align 3
ok_msg:
  .ascii "sigstop ok\n"
