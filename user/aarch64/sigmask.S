//
// Signal mask + SA_RESTART demo.
// 1) Block SIGUSR1, kill(self), yield — handler must not run while blocked.
// 2) Unblock, yield — handler runs once.
// 3) Install SA_RESTART, kill(self), sleep — handler runs then sleep restarts.
// SIGPROCMASK=207, SIGACTION=205, KILL=204, GETPID=86, YIELD=23, SLEEP=28.
//
// Writable scratch at 0xfffff000 (bottom of initial stack page; link.ld is RX-only).
//

  .text
  .global _start
  .type _start, @function
_start:
  // Frame: [sp+0] mask/timespec, [sp+16] DaveSigaction
  sub sp, sp, #32
  movz x9, #0xf000
  movk x9, #0xffff, lsl #16     // &ran = 0xfffff000
  str wzr, [x9]

  // ---- block SIGUSR1 ----
  movz w0, #0x400               // bit 10 = SIGUSR1
  str w0, [sp]
  movz x0, #0                   // SIG_BLOCK
  mov x1, sp
  movz x2, #0
  movz x16, #207                // SIGPROCMASK
  svc #0
  cmp x0, #0
  b.ne fail

  stp xzr, xzr, [sp, #16]
  adr x0, handler
  str x0, [sp, #16]
  movz x0, #10                  // SIGUSR1
  add x1, sp, #16
  movz x2, #0
  movz x16, #205
  svc #0
  cmp x0, #0
  b.ne fail

  movz x16, #86                 // getpid
  svc #0
  movz x1, #10
  movz x16, #204                // kill
  svc #0
  cmp x0, #0
  b.ne fail

  // Still blocked — yield must not enter the handler.
  movz x16, #23
  svc #0
  movz x9, #0xf000
  movk x9, #0xffff, lsl #16
  ldr w1, [x9]
  cbnz w1, fail

  // ---- unblock ----
  movz w0, #0x400
  str w0, [sp]
  movz x0, #1                   // SIG_UNBLOCK
  mov x1, sp
  movz x2, #0
  movz x16, #207
  svc #0
  cmp x0, #0
  b.ne fail

  movz x16, #23                 // yield → deliver
  svc #0
  movz x9, #0xf000
  movk x9, #0xffff, lsl #16
  ldr w1, [x9]
  cmp w1, #1
  b.ne fail

  // ---- SA_RESTART + sleep ----
  str wzr, [x9]
  stp xzr, xzr, [sp, #16]
  adr x0, handler
  str x0, [sp, #16]
  movz w0, #1                   // SA_RESTART
  str w0, [sp, #28]
  movz x0, #10
  add x1, sp, #16
  movz x2, #0
  movz x16, #205
  svc #0
  cmp x0, #0
  b.ne fail

  movz x16, #86
  svc #0
  movz x1, #10
  movz x16, #204
  svc #0

  // timespec 100ms (100000000 = 0x5f5e100)
  stp xzr, xzr, [sp]
  movz x0, #0xE100
  movk x0, #0x5F5, lsl #16
  str x0, [sp, #8]
  mov x0, sp
  movz x1, #0
  movz x16, #28                 // THREAD_SLEEP
  svc #0
  cmp x0, #0
  b.ne fail
  movz x9, #0xf000
  movk x9, #0xffff, lsl #16
  ldr w1, [x9]
  cmp w1, #1
  b.ne fail

  adr x1, ok_msg
  movz x2, #11
  movz x0, #1
  movz x16, #4
  svc #0

  movz x0, #0
  movz x16, #12
  svc #0

fail:
  movz x0, #1
  movz x16, #12
  svc #0
1:
  wfe
  b 1b

  .align 2
handler:
  movz x0, #0xf000
  movk x0, #0xffff, lsl #16
  movz w1, #1
  str w1, [x0]
  ret

  .align 3
ok_msg:
  .ascii "sigmask ok\n"
