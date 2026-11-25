#ifndef DAVEOS_UACCESS_H_
#define DAVEOS_UACCESS_H_

#include <stddef.h>
#include <stdint.h>

/*
 * Copy between kernel buffers and the current process's user address space.
 * User VAs must fall in mapped L2/L3 pages (not the cloned identity L1
 * blocks), so EL0 cannot reach kernel RAM or MMIO through "user" pointers.
 *
 * Returns 0 on success, -1 on fault / bad range / no current process.
 */

int copyin(void *dst, uintptr_t user_src, size_t len);
int copyout(uintptr_t user_dst, const void *src, size_t len);

#endif /* DAVEOS_UACCESS_H_ */
