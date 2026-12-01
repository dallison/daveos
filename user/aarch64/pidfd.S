//
// pidfd / clone demo: clone(CLONE_PIDFD), child exits 7; parent waitid(P_PIDFD).
// Also pidfd_open + pidfd_send_signal (SIGTERM=15) on a second child.
// CLONE=247, PIDFD_OPEN=248, PIDFD_SEND_SIGNAL=249, WAITID=250.
// WRITE=4, EXIT=12, GETPID=86.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #64

  // ---- Test 1: clone(CLONE_PIDFD) + waitid(P_PIDFD) ----
  // parent_tid (&pidfd) at [sp]
  str wzr, [sp]
  movz x0, #0x1000              // CLONE_PIDFD
  movz x1, #0                   // child_stack (share SP)
  mov x2, sp                    // parent_tid -> pidfd
  movz x3, #0                   // tls
  movz x4, #0                   // child_tid
  movz x8, #220                // DAVEOS_SYS_CLONE
  svc #0
  cbz x0, child_exit7
  cmp x0, #0
  b.lt fail

  // waitid(P_PIDFD, pidfd, &info, WEXITED)
  ldr w1, [sp]                  // id = pidfd
  cmp w1, #0
  b.lt fail
  movz x0, #3                   // P_PIDFD
  add x2, sp, #16               // DaveosSiginfo at [sp+16]
  movz x3, #4                   // WEXITED
  movz x8, #95                // DAVEOS_SYS_WAITID
  svc #0
  cmp x0, #0
  b.ne fail
  ldr w2, [sp, #16+20]          // si_status at offset 20
  cmp w2, #7
  b.ne fail
  ldr w2, [sp, #16+8]           // si_code at offset 8
  cmp w2, #1                    // CLD_EXITED
  b.ne fail

  // close pidfd
  ldr w0, [sp]
  movz x8, #57                  // CLOSE
  svc #0

  // ---- Test 2: fork + pidfd_open + pidfd_send_signal + waitid ----
  movz x0, #17                 // SIGCHLD (clone as fork)
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  movz x8, #220                // FORK
  svc #0
  cbz x0, child_spin
  cmp x0, #0
  b.lt fail
  str w0, [sp, #4]              // save child pid

  mov x0, x0                    // pid
  movz x1, #0                   // flags
  movz x8, #434                // PIDFD_OPEN
  svc #0
  cmp x0, #0
  b.lt fail
  str w0, [sp]                  // pidfd

  mov x0, x0
  movz x1, #15                  // SIGTERM
  movz x2, #0                   // info
  movz x3, #0                   // flags
  movz x8, #424                // PIDFD_SEND_SIGNAL
  svc #0
  cmp x0, #0
  b.ne fail

  movz x0, #3                   // P_PIDFD
  ldr w1, [sp]
  add x2, sp, #16
  movz x3, #4                   // WEXITED
  movz x8, #95
  svc #0
  cmp x0, #0
  b.ne fail
  ldr w2, [sp, #16+8]           // si_code
  cmp w2, #2                    // CLD_KILLED
  b.ne fail
  ldr w2, [sp, #16+20]          // si_status
  cmp w2, #15                   // SIGTERM
  b.ne fail

  ldr w0, [sp]
  movz x8, #57
  svc #0

  adr x1, ok_msg
  movz x2, #9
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

child_exit7:
  movz x0, #7
  movz x8, #94
  svc #0
2:
  wfe
  b 2b

child_spin:
  // Wait to be killed.
3:
  wfe
  b 3b

  .align 3
ok_msg:
  .ascii "pidfd ok\n"
