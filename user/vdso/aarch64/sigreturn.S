// __kernel_rt_sigreturn — Linux aarch64 vdso name; __NR_rt_sigreturn = 139.
  .text
  .global __kernel_rt_sigreturn
  .type __kernel_rt_sigreturn, @function
__kernel_rt_sigreturn:
  movz x8, #139                 // __NR_rt_sigreturn
  svc #0
  // Should not return; if it does, park.
1:
  b 1b
  .size __kernel_rt_sigreturn, . - __kernel_rt_sigreturn
