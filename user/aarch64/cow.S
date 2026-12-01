//
// COW fork demo: parent stores a marker, forks, child overwrites it,
// parent still sees the original (copy-on-write broke for the child only).
// FORK=200, WAITPID=201, WRITE=4, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #32
  movz w0, #0x11
  strb w0, [sp]                 // marker on a private (then COW-shared) stack page

  movz x0, #17                 // SIGCHLD (clone as fork)
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  movz x8, #220                // FORK
  svc #0
  cbz x0, child

  // Parent: wait for child
  str x0, [sp, #8]
  ldr x0, [sp, #8]
  add x1, sp, #16               // &status
  movz x2, #0                   // options
  mov x3, xzr                  // rusage (wait4)
  movz x8, #260                // WAITPID
  svc #0
  cmp x0, #0
  b.lt fail
  ldr w2, [sp, #16]
  cmp w2, #0
  b.ne fail
  ldrb w2, [sp]
  cmp w2, #0x11                 // parent copy unchanged
  b.ne fail

  adr x1, ok_msg
  movz x2, #7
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
  movz w0, #0x22
  strb w0, [sp]                 // COW break
  ldrb w1, [sp]
  cmp w1, #0x22
  b.ne child_fail
  movz x0, #0
  movz x8, #94
  svc #0

child_fail:
  movz x0, #1
  movz x8, #94
  svc #0
2:
  wfe
  b 2b

  .align 3
ok_msg:
  .ascii "cow ok\n"
