//
// Portable cpu_memory_barrier() — AArch64 DMB ISH.
//

  .text

  .global cpu_memory_barrier
  .type cpu_memory_barrier, @function
cpu_memory_barrier:
  dmb ish
  ret

  /* Complete cache maintenance and MMIO before handing off to external DMA. */
  .global cpu_dma_barrier
  .type cpu_dma_barrier, @function
cpu_dma_barrier:
  dsb sy
  ret

  /* Publish a page of code through its aligned kernel alias. The user
   * translation may not be installed (or active) yet. CTR_EL0 line sizes
   * are log2(words), and the I and D line sizes can differ. */
  .global cpu_sync_exec_page
  .type cpu_sync_exec_page, @function
cpu_sync_exec_page:
  mrs x1, ctr_el0
  mov x2, #4
  ubfx x3, x1, #16, #4
  lsl x3, x2, x3
  mov x4, x0
  add x5, x0, #4096
1:
  dc cvau, x4
  add x4, x4, x3
  cmp x4, x5
  b.lo 1b
  dsb ish

  // Only a PIPT I-cache can safely be targeted by the kernel alias alone.
  ubfx x3, x1, #14, #2
  cmp x3, #3
  b.ne 3f
  and x3, x1, #15
  lsl x3, x2, x3
2:
  ic ivau, x0
  add x0, x0, x3
  cmp x0, x5
  b.lo 2b
  b 4f
3:
  ic ialluis
4:
  dsb ish
  isb
  ret

  /* Invalidate one VA to PoC so device DMA writes are visible to the CPU.
   * Must NOT clean: a clean after inbound DMA can write a stale line back
   * over the data the device just placed in RAM. */
  .global cpu_dcache_invalidate_va
  .type cpu_dcache_invalidate_va, @function
cpu_dcache_invalidate_va:
  dc ivac, x0
  dsb ish
  ret

  /* Clean one VA to PoC so the device sees guest writes (avail ring / descs). */
  .global cpu_dcache_clean_va
  .type cpu_dcache_clean_va, @function
cpu_dcache_clean_va:
  dc cvac, x0
  dsb ish
  ret

  /* Range ops: one DC per line, a single DSB at the end (x0=va, x1=bytes).
   * Reject empty/overflowing ranges so a bad length cannot walk the VA space. */
  .global cpu_dcache_invalidate_range
  .type cpu_dcache_invalidate_range, @function
cpu_dcache_invalidate_range:
  cbz x1, 3f
  adds x2, x0, x1
  b.cs 3f
  mov x1, x2
  bic x0, x0, #63
1:
  cmp x0, x1
  b.hs 2f
  dc ivac, x0
  add x0, x0, #64
  b 1b
2:
  dsb ish
3:
  ret

  .global cpu_dcache_clean_range
  .type cpu_dcache_clean_range, @function
cpu_dcache_clean_range:
  cbz x1, 3f
  adds x2, x0, x1
  b.cs 3f
  mov x1, x2
  bic x0, x0, #63
1:
  cmp x0, x1
  b.hs 2f
  dc cvac, x0
  add x0, x0, #64
  b 1b
2:
  dsb ish
3:
  ret

  .global cpu_dcache_clean_lines
  .type cpu_dcache_clean_lines, @function
cpu_dcache_clean_lines:
  cbz x1, 2f
  adds x2, x0, x1
  b.cs 2f
  mov x1, x2
  bic x0, x0, #63
1:
  cmp x0, x1
  b.hs 2f
  dc cvac, x0
  add x0, x0, #64
  b 1b
2:
  dsb ish
  ret
