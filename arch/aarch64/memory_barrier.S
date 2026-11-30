//
// Portable cpu_memory_barrier() — AArch64 DMB ISH.
//

  .text

  .global cpu_memory_barrier
  .type cpu_memory_barrier, @function
cpu_memory_barrier:
  dmb ish
  ret

  /* Clean+invalidate one VA to PoC so DMA writes (virtio used rings) are visible. */
  .global cpu_dcache_invalidate_va
  .type cpu_dcache_invalidate_va, @function
cpu_dcache_invalidate_va:
  dc civac, x0
  dsb ish
  ret

  /* Clean one VA to PoC so the device sees guest writes (avail ring / descs). */
  .global cpu_dcache_clean_va
  .type cpu_dcache_clean_va, @function
cpu_dcache_clean_va:
  dc cvac, x0
  dsb ish
  ret
