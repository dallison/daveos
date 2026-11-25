#ifndef DAVEOS_VMM_H_
#define DAVEOS_VMM_H_

#include <stdint.h>

/*
 * User virtual layout (TTBR0, low 39-bit half):
 *   0x80000000  user ELF / stack (see USER_*).
 *
 * Kernel lives on TTBR1 (KERNEL_VA_BASE + PA). User L1 tables are empty
 * aside from explicit user mappings — no identity clone.
 */

#define USER_CODE_BASE 0x80000000UL
#define USER_STACK_BASE 0x80010000UL
#define USER_STACK_PAGES 2u
#define USER_STACK_TOP (USER_STACK_BASE + USER_STACK_PAGES * 4096u)

#define USER_VA_MIN USER_CODE_BASE

#define VMM_PAGE_RX_EL0 1u
#define VMM_PAGE_RW_EL0 2u
#define VMM_PAGE_R_EL0 3u

typedef struct AddrSpace {
  uint64_t *l1;
} AddrSpace;

void vmm_init(void);

uint64_t *vmm_kernel_l1(void);

int vmm_user_create(AddrSpace *as);

/* |pa| is a physical address (stored in the PTE). */
int vmm_map_page(AddrSpace *as, uintptr_t va, uintptr_t pa, unsigned flags);

/* Deep-copy every user page from |src| into a fresh |dst| address space. */
int vmm_clone(AddrSpace *dst, const AddrSpace *src);

void vmm_destroy(AddrSpace *as);

void vmm_activate(AddrSpace *as);
void vmm_activate_kernel(void);

#endif /* DAVEOS_VMM_H_ */
