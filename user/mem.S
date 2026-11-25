//
// EL0 brk + anonymous mmap demo.
// BRK=202, MMAP=64, MUNMAP=65, WRITE=4, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  // Query break.
  movz x0, #0
  movz x16, #202               // DAVEOS_SYS_BRK
  svc #0
  mov x19, x0                  // old brk

  // Grow heap by one page.
  add x0, x19, #0x1000
  movz x16, #202
  svc #0
  cmp x0, x19
  b.eq fail
  mov x20, x0                  // new brk

  // Store a marker in the new page (at old brk).
  movz w1, #0x41               // 'A'
  strb w1, [x19]
  ldrb w2, [x19]
  cmp w2, #0x41
  b.ne fail

  // Anonymous mmap one page: addr=0, len=0x1000, PROT_READ|WRITE, PRIVATE|ANON
  movz x0, #0
  movz x1, #0x1000
  movz x2, #0x3                // PROT_READ|PROT_WRITE
  movz x3, #0x22               // MAP_PRIVATE|MAP_ANONYMOUS
  movz x16, #64                // DAVE_SYS_MMAP
  svc #0
  cmp x0, #0
  b.lt fail
  mov x21, x0

  movz w1, #0x42               // 'B'
  strb w1, [x21]
  ldrb w2, [x21]
  cmp w2, #0x42
  b.ne fail

  mov x0, x21
  movz x1, #0x1000
  movz x16, #65                // DAVE_SYS_MUNMAP
  svc #0
  cmp x0, #0
  b.ne fail

  // Shrink brk back.
  mov x0, x19
  movz x16, #202
  svc #0
  cmp x0, x19
  b.ne fail

  adr x1, ok_msg
  movz x2, #13                 // strlen("heap mmap ok\n")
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

  .align 3
ok_msg:
  .ascii "heap mmap ok\n"
