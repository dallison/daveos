#ifndef DAVEOS_MMU_H_
#define DAVEOS_MMU_H_

/* Identity-map MMIO as Device and RAM as Normal, then enable the MMU. */
void mmu_init(void);

#endif /* DAVEOS_MMU_H_ */
