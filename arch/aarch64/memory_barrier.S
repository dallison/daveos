//
// Portable cpu_memory_barrier() — AArch64 DMB ISH.
//

  .text

  .global cpu_memory_barrier
  .type cpu_memory_barrier, @function
cpu_memory_barrier:
  dmb ish
  ret
