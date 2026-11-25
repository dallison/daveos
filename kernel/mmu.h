#ifndef DAVEOS_MMU_H_
#define DAVEOS_MMU_H_

/*
 * Board code (plat/<board>/mmu.c) fills the identity map and enables the MMU.
 * mmu_enable() + the L1 table live in kernel/mmu_enable.S.
 */
void mmu_init(void);

#endif /* DAVEOS_MMU_H_ */
