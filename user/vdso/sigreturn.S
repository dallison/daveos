// __kernel_rt_sigreturn — Linux aarch64 vdso name for DAVEOS_SYS_SIGRETURN.
  .text
  .global __kernel_rt_sigreturn
  .type __kernel_rt_sigreturn, @function
__kernel_rt_sigreturn:
  movz x16, #206                 // DAVEOS_SYS_SIGRETURN
  svc #0
  // Should not return; if it does, park.
1:
  b 1b
  .size __kernel_rt_sigreturn, . - __kernel_rt_sigreturn
