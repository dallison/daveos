// EL2 monitor vectors. Entered with the EL2 MMU off, so the handler uses
// physical addresses only.

  .text
  .p2align 11
  .global el2_vectors
el2_vectors:
  .org el2_vectors + 0x000
  b el2_unexpected
  .org el2_vectors + 0x080
  b el2_unexpected
  .org el2_vectors + 0x100
  b el2_unexpected
  .org el2_vectors + 0x180
  b el2_unexpected
  .org el2_vectors + 0x200
  b el2_sync_current
  .org el2_vectors + 0x280
  b el2_unexpected
  .org el2_vectors + 0x300
  b el2_unexpected
  .org el2_vectors + 0x380
  b el2_unexpected
  .org el2_vectors + 0x400
  b el2_sync_lower
  .org el2_vectors + 0x480
  b el2_unexpected
  .org el2_vectors + 0x500
  b el2_unexpected
  .org el2_vectors + 0x580
  b el2_unexpected

el2_sync_current:
el2_unexpected:
  b el2_reset_guest

el2_sync_lower:
  mrs x0, S3_4_C5_C2_0           // ESR_EL2
  lsr x1, x0, #26
  cmp x1, #0x16                 // HVC64
  b.ne el2_reset_guest
  // Watchdog kick from the guest, using physical MMIO.
#ifdef DAVEOS_BOARD_RPI4
  movz x2, #0x0000
  movk x2, #0xfe10, lsl #16     // BCM PM
  movz w3, #0xffff
  movk w3, #0x5a00, lsl #16
  str w3, [x2, #0x24]
  ldr w4, [x2, #0x1c]
  and w4, w4, #0xffffffcf
  orr w4, w4, #0x20
  movz w5, #0
  movk w5, #0x5a00, lsl #16
  orr w4, w4, w5
  str w4, [x2, #0x1c]
#else
  movz x2, #0x0000
  movk x2, #0x0f00, lsl #16     // QEMU sbsa-gwdt refresh
  str wzr, [x2]
#endif
  eret

el2_reset_guest:
  adrp x0, el2_guest_entry
  add x0, x0, :lo12:el2_guest_entry
  ldr x1, [x0]
  msr S3_4_C4_C0_1, x1           // ELR_EL2
  mov x1, #0x3c5
  msr S3_4_C4_C0_0, x1           // SPSR_EL2
  eret

  .section ".bss", "aw", @nobits
  .p2align 3
  .global el2_guest_entry
el2_guest_entry:
  .quad 0
  .p2align 4
  .global el2_stack
el2_stack:
  .space 4096
