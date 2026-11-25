#ifndef DAVEOS_PMM_H_
#define DAVEOS_PMM_H_

#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 4096u

void pmm_init(void);

/* Allocate one zeroed 4K frame. Returns a high-VA kernel pointer, or NULL. */
void *pmm_alloc(void);

void pmm_free(void *page);

/* Pages free / total in the managed RAM pool (after kernel image). */
size_t pmm_free_count(void);
size_t pmm_total_count(void);

#endif /* DAVEOS_PMM_H_ */
