//
// Bare-metal entry: set SP, enable FP/SIMD for DaveCC libc, then daveos_main().
// Board load address and early map live under plat/<board>/.
// QEMU aarch64 virt passes a DTB physical address in x0 (/chosen/bootargs).
//

  .section ".text.boot", "ax"
  .global _start
  .type _start, @function

_start:
  // Preserve firmware DTB across a possible EL2→EL1 drop (x20 is free).
  mov x20, x0
  bl maybe_drop_to_el1
  mov x0, x20

  // Preserve firmware DTB pointer before any other use of x0.
  adrp x1, boot_dtb_pa
  add x1, x1, :lo12:boot_dtb_pa
  str x0, [x1]

  adrp x0, stack_top
  add x0, x0, :lo12:stack_top
  mov sp, x0

  // Enable FP/ASIMD at EL1 (CPACR_EL1.FPEN = 0b11). DaveCC libc may save
  // d0-d7; with FPEN=0 that traps to the unhandled vector.
  mrs x0, CPACR_EL1
  orr x0, x0, #(3 << 20)
  msr CPACR_EL1, x0
  isb

  // MMU with identity+high, still at a physical PC. Jump high next so any
  // saved LR in C frames stays consistent, then capture cmdline while the
  // low identity map still reaches the DTB, then drop TTBR0 identity.
  // VBAR must be programmed after the jump so vectors are high VAs.
  bl mmu_init
  bl mmu_jump_higher_half
  bl mmu_enable_icache

  // Boot CPU's CpuLocal is g_cpus[0]. Secondaries set TPIDR in smp.S.
  adrp x0, g_cpus
  add x0, x0, :lo12:g_cpus
  msr TPIDR_EL1, x0

  // Install vectors before walking the FDT so translation faults print.
  bl exceptions_init

  adrp x0, boot_dtb_pa
  add x0, x0, :lo12:boot_dtb_pa
  ldr x0, [x0]
  bl cmdline_capture

  bl mmu_drop_identity
  bl daveos_main
1:
  wfe
  b 1b


  .section ".bss", "aw", @nobits
  .p2align 3
  .global boot_dtb_pa
boot_dtb_pa:
  .quad 0

  .p2align 12
  .global stack_guard
stack_guard:
  .space 4096
  .global stack_base
stack_base:
  .space 65536
  .global stack_top
stack_top:
