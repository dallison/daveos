//
// select demo: eventfd init=1 in readfds, timeout 0.
// SELECT=213, EVENTFD=208, CLOSE=3, EXIT=12, WRITE=4.
// DaveFdSet is uint64_t; DaveTimeval is 2x int64.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #48

  movz x0, #1
  movz x1, #0
  movz x16, #208
  svc #0
  cmp x0, #0
  b.lt fail
  mov x19, x0                   // fd (expect 3 after stdio)
  cmp x19, #3
  b.ne fail

  // readfds at sp: bit 3 set
  movz x0, #8
  str x0, [sp]

  // timeval at sp+16: 0,0
  stp xzr, xzr, [sp, #16]

  movz w0, #4                   // nfds
  mov x1, sp                    // read
  movz x2, #0                   // write
  movz x3, #0                   // except
  add x4, sp, #16               // tv
  movz x16, #213                // SELECT
  svc #0
  cmp x0, #0
  b.le fail
  ldr x0, [sp]
  tst x0, #8
  b.eq fail

  mov x0, x19
  movz x16, #3
  svc #0

  adr x1, ok_msg
  movz x2, #10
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
  .ascii "select ok\n"
