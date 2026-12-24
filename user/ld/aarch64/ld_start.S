/*
 * AArch64 entry for /lib/ld-daveos.so. Kernel leaves SP at argc; we keep
 * that layout, hand off to C (ld_main), then jump to AT_ENTRY (x0).
 */
  .text
  .global _start
  .type _start, @function
_start:
  mov x19, sp

  /* Skip argc, argv, envp to reach auxv. */
  ldr x0, [sp]                 /* argc */
  add x1, sp, #8               /* argv */
  add x0, x0, #1
  lsl x0, x0, #3
  add x1, x1, x0               /* envp */
1:
  ldr x0, [x1], #8
  cbnz x0, 1b                  /* skip envp strings */

  /* x1 -> auxv. Find AT_BASE (7). */
  mov x20, #0                  /* AT_BASE */
  mov x21, #0                  /* AT_ENTRY */
  mov x22, #0                  /* AT_PHDR */
  mov x23, #0                  /* AT_PHNUM */
2:
  ldp x0, x2, [x1], #16
  cbz x0, 3f                   /* AT_NULL */
  cmp x0, #7                   /* AT_BASE */
  csel x20, x2, x20, eq
  cmp x0, #9                   /* AT_ENTRY */
  csel x21, x2, x21, eq
  cmp x0, #3                   /* AT_PHDR */
  csel x22, x2, x22, eq
  cmp x0, #5                   /* AT_PHNUM */
  csel x23, x2, x23, eq
  b 2b
3:
  /* Fixed-address ET_EXEC: no self-reloc. ld_main(...)->entry */
  mov x0, x19
  mov x1, x20
  mov x2, x21
  mov x3, x22
  mov x4, x23
  bl ld_main

  /* Restore user stack and jump to the executable entry. */
  mov sp, x19
  br x0

  /* Target of a PLT slot RTLD_LAZY could not resolve. The PLT leaves the
   * slot's address in x16. */
  .global ld_unresolved_call
  .type ld_unresolved_call, @function
ld_unresolved_call:
  mov x0, x16
  b ld_report_unresolved

  /* TLSDESC static resolver: x0 points at { resolver, tp_offset }. */
  .global ld_tlsdesc_return
  .type ld_tlsdesc_return, @function
ld_tlsdesc_return:
  ldr x0, [x0, #8]
  ret

  /* TLSDESC dynamic resolver. x0 points at { resolver, tls_index* }.
   * Must preserve every register except x0. */
  .global ld_tlsdesc_dynamic
  .type ld_tlsdesc_dynamic, @function
ld_tlsdesc_dynamic:
  stp x1, x2, [sp, #-16]!
  stp x3, x4, [sp, #-16]!
  stp x5, x6, [sp, #-16]!
  stp x7, x8, [sp, #-16]!
  stp x9, x10, [sp, #-16]!
  stp x11, x12, [sp, #-16]!
  stp x13, x14, [sp, #-16]!
  stp x15, x16, [sp, #-16]!
  stp x17, x18, [sp, #-16]!
  stp x29, x30, [sp, #-16]!
  stp q0, q1, [sp, #-32]!
  stp q2, q3, [sp, #-32]!
  stp q4, q5, [sp, #-32]!
  stp q6, q7, [sp, #-32]!
  ldr x0, [x0, #8]
  bl ld_tlsdesc_dynamic_addr
  ldp q6, q7, [sp], #32
  ldp q4, q5, [sp], #32
  ldp q2, q3, [sp], #32
  ldp q0, q1, [sp], #32
  ldp x29, x30, [sp], #16
  ldp x17, x18, [sp], #16
  ldp x15, x16, [sp], #16
  ldp x13, x14, [sp], #16
  ldp x11, x12, [sp], #16
  ldp x9, x10, [sp], #16
  ldp x7, x8, [sp], #16
  ldp x5, x6, [sp], #16
  ldp x3, x4, [sp], #16
  ldp x1, x2, [sp], #16
  ret

  .global syscall
  .type syscall, @function
syscall:
  mov x8, x0
  mov x0, x1
  mov x1, x2
  mov x2, x3
  mov x3, x4
  mov x4, x5
  mov x5, x6
  svc #0
  ret
