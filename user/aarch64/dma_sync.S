//
// AArch64 implementation of user/services/dma_sync.h.
//
// The kernel sets SCTLR_EL1.UCI, which allows DC CVAC and DC CIVAC at EL0.
// DC IVAC is always undefined at EL0, so both directions clean and
// invalidate. Lines are 64 bytes, as in arch/aarch64/memory_barrier.S.
//

  .text

  .global dma_barrier
  .type dma_barrier, @function
dma_barrier:
  dsb sy
  ret

  /* x0 = address, x1 = bytes. Empty and overflowing ranges do nothing. */
  .global dma_sync_for_device
  .type dma_sync_for_device, @function
  .global dma_sync_for_cpu
  .type dma_sync_for_cpu, @function
dma_sync_for_device:
dma_sync_for_cpu:
  cbz x1, 3f
  adds x2, x0, x1
  b.cs 3f
  bic x0, x0, #63
1:
  cmp x0, x2
  b.hs 2f
  dc civac, x0
  add x0, x0, #64
  b 1b
2:
  dsb sy
3:
  ret
