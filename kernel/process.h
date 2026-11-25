#ifndef DAVEOS_PROCESS_H_
#define DAVEOS_PROCESS_H_

#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

/* Exit status when EL0 dies on a page / permission fault. */
#define PROC_EXIT_FAULT (-11)

typedef struct Process {
  struct Process *next;
  uint32_t id;
  int exit_status;
  AddrSpace as;
  uintptr_t entry;
  uintptr_t stack_top;
} Process;

extern Process *proc_current;

void proc_init(void);

/*
 * Allocate a process, load an AArch64 ELF64 image into a fresh address
 * space, and map a kernel-provided user stack. Does not enter EL0.
 */
Process *proc_create_elf(const void *elf_image, size_t elf_len);

/* Switch to the process AS and enter EL0. Returns the EXIT/ABORT/fault status. */
long proc_run(Process *p);

/* Unlink, free user pages/tables, and free the process. */
void proc_destroy(Process *p);

/*
 * EL0 EXIT / fault path: record status, tear down current process AS, restore
 * kernel TTBR0, return from enter_el0 / proc_run. Does not return.
 */
__attribute__((noreturn)) void proc_exit_current(int status);

#endif /* DAVEOS_PROCESS_H_ */
