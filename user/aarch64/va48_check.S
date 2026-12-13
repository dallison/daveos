//
// Item 249: stack under 1<<48, mmap >512 MiB, brk past old USER_HEAP_MAX.
// Static (no DSOs) so brk can grow through the old DSO window.
// SYS: WRITE=64, BRK=214, MMAP=222, MUNMAP=215, EXIT=94.
//

  .text
  .global _start
  .type _start, @function
_start:
  // --- stack must sit in [TASK_SIZE-8MiB, TASK_SIZE) ---
  mov x0, sp
  // TASK_SIZE = 1<<48
  mov x1, #1
  lsl x1, x1, #48
  cmp x0, x1
  b.hs fail_stack
  // limit = TASK_SIZE - 8MiB
  movz x2, #0x8000, lsl #16   // 8 MiB
  sub x2, x1, x2
  cmp x0, x2
  b.lo fail_stack

  adr x1, stack_ok_msg
  movz x2, #9
  movz x0, #1
  movz x8, #64
  svc #0

  // --- mmap 600 MiB (past old 512 MiB window) ---
  // 600 MiB = 0x25800000
  movz x0, #0
  movz x1, #0x2580, lsl #16
  movz x2, #0x3                // PROT_READ|PROT_WRITE
  movz x3, #0x22               // MAP_PRIVATE|MAP_ANONYMOUS
  movn x4, #0                  // fd = -1
  movz x5, #0
  movz x8, #222
  svc #0
  cmp x0, #0
  b.lt fail_mmap
  mov x19, x0                  // base
  movz x20, #0x2580, lsl #16   // len

  // Touch first and last byte.
  movz w1, #1
  strb w1, [x19]
  add x2, x19, x20
  sub x2, x2, #1
  movz w1, #2
  strb w1, [x2]

  mov x0, x19
  mov x1, x20
  movz x8, #215
  svc #0
  cmp x0, #0
  b.ne fail_mmap

  adr x1, mmap_ok_msg
  movz x2, #11
  movz x0, #1
  movz x8, #64
  svc #0

  // --- brk past old USER_HEAP_MAX (0x90000000) ---
  movz x0, #0
  movz x8, #214
  svc #0
  mov x19, x0                  // old brk

  // new brk = 0x90100000
  movz x0, #0x9010, lsl #16
  movz x8, #214
  svc #0
  // On success brk returns the new break (== requested).
  movz x1, #0x9010, lsl #16
  cmp x0, x1
  b.ne fail_brk

  // Touch the last byte of the grown region.
  sub x2, x0, #1
  movz w1, #0x5a
  strb w1, [x2]
  ldrb w2, [x2]
  cmp w2, #0x5a
  b.ne fail_brk

  // Shrink back.
  mov x0, x19
  movz x8, #214
  svc #0

  adr x1, brk_ok_msg
  movz x2, #12
  movz x0, #1
  movz x8, #64
  svc #0

  adr x1, all_ok_msg
  movz x2, #8
  movz x0, #1
  movz x8, #64
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

fail_stack:
  adr x1, fail_stack_msg
  movz x2, #16
  b print_fail
fail_mmap:
  adr x1, fail_mmap_msg
  movz x2, #15
  b print_fail
fail_brk:
  adr x1, fail_brk_msg
  movz x2, #14
  b print_fail
print_fail:
  movz x0, #1
  movz x8, #64
  svc #0
  movz x0, #1
  movz x8, #94
  svc #0
1:
  wfe
  b 1b

  .align 3
stack_ok_msg:
  .ascii "stack_ok\n"
mmap_ok_msg:
  .ascii "mmap600_ok\n"
brk_ok_msg:
  .ascii "brk_past_ok\n"
all_ok_msg:
  .ascii "VA48_OK\n"
fail_stack_msg:
  .ascii "va48 FAIL stack\n"
fail_mmap_msg:
  .ascii "va48 FAIL mmap\n"
fail_brk_msg:
  .ascii "va48 FAIL brk\n"
