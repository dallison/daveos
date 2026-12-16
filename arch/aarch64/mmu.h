#pragma once

#include <stdint.h>

/*
 * Board early MMU bring-up (identity + high half on a shared L1).
 * boot.S calls the extern "C" wrappers; mmu_jump_higher_half lives in
 * arch/aarch64/mmu_enable.S and is assembly-only.
 */
class Mmu {
 public:
  /* Fill L1, program TTBR0+TTBR1, enable MMU; still at a physical PC. */
  void init();

  /* After the higher-half jump: TTBR0 → empty user L1. */
  void drop_identity();

  void switch_user_ttbr(uint64_t phys_l1);
};

extern Mmu mmu;

/* C linkage for boot.S. */
extern "C" {
void mmu_init(void);
void mmu_jump_higher_half(void);
void mmu_drop_identity(void);
/* Install a user root without invalidating the TLB. */
void mmu_set_ttbr0(uint64_t phys_l0);
void mmu_switch_ttbr0(uint64_t phys_l0);
}

