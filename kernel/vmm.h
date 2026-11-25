#ifndef DAVEOS_VMM_H_
#define DAVEOS_VMM_H_

#include <stdint.h>

/*
 * User virtual layout (TTBR0, 39-bit / 4K):
 *   0x80000000  user text (RX, EL0)
 *   0x80010000  user stack base (grows up to USER_STACK_TOP)
 *
 * L1[0]/L1[1] stay identity (MMIO + kernel RAM) so EL1 can run after svc
 * without switching tables mid-handler.
 */

#define USER_CODE_BASE 0x80000000UL
#define USER_STACK_BASE 0x80010000UL
#define USER_STACK_PAGES 2u
#define USER_STACK_TOP (USER_STACK_BASE + USER_STACK_PAGES * 4096u)

/* Lowest VA that may be treated as user memory (L1 index 2+). */
#define USER_VA_MIN USER_CODE_BASE

#define VMM_PAGE_RX_EL0 1u /* Normal, EL0 read/exec, EL1 read */
#define VMM_PAGE_RW_EL0 2u /* Normal, EL0/EL1 read/write, UXN */
#define VMM_PAGE_R_EL0 3u  /* Normal, EL0/EL1 read, no exec */

typedef struct AddrSpace {
  uint64_t *l1;
} AddrSpace;

void vmm_init(void);

/* Kernel identity L1 used at boot. */
uint64_t *vmm_kernel_l1(void);

/* Allocate L1, clone kernel identity blocks into as. Returns 0 or -1. */
int vmm_user_create(AddrSpace *as);

int vmm_map_page(AddrSpace *as, uintptr_t va, uintptr_t pa, unsigned flags);

/* Free user L2/L3 tables and leaf pages; free L1. Switch away first. */
void vmm_destroy(AddrSpace *as);

void vmm_activate(AddrSpace *as);
void vmm_activate_kernel(void);

#endif /* DAVEOS_VMM_H_ */
