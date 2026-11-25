#ifndef DAVEOS_MMU_H_
#define DAVEOS_MMU_H_

/*
 * Board code (plat/<board>/mmu.c) fills the early L1 (identity + high half)
 * and enables the MMU. boot.S then jumps to the high half and drops identity.
 * mmu_enable() / mmu_jump_higher_half() live in kernel/mmu_enable.S.
 */
void mmu_init(void);
void mmu_jump_higher_half(void);
void mmu_drop_identity(void);

#endif /* DAVEOS_MMU_H_ */
