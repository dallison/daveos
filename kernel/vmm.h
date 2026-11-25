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

#define VMM_PAGE_RX_EL0 1u /* Normal, EL0 read/exec, EL1 read */
#define VMM_PAGE_RW_EL0 2u /* Normal, EL0/EL1 read/write, UXN */

typedef struct AddrSpace {
  uint64_t *l1;
} AddrSpace;

void vmm_init(void);

/* Kernel identity L1 used at boot. */
uint64_t *vmm_kernel_l1(void);

AddrSpace *vmm_user_create(void);
int vmm_map_page(AddrSpace *as, uintptr_t va, uintptr_t pa, unsigned flags);
void vmm_activate(AddrSpace *as);
void vmm_activate_kernel(void);

/*
 * Build a user AS, copy [image, image+image_len) to USER_CODE_BASE, map a
 * stack, activate it. Returns 0 or -1.
 */
int vmm_prepare_user(AddrSpace **out_as, const void *image, unsigned image_len);

#endif /* DAVEOS_VMM_H_ */
