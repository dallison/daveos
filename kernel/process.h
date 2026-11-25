#ifndef DAVEOS_PROCESS_H_
#define DAVEOS_PROCESS_H_

#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

#include "thread.h"

/* Exit status when EL0 dies on a page / permission fault. */
#define PROC_EXIT_FAULT (-11)

typedef enum {
  PROC_LIVE = 0,
  PROC_ZOMBIE = 1,
} ProcState;

typedef struct Process {
  struct Process *next;
  struct Process *parent;
  uint32_t id;
  ProcState state;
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

/*
 * Switch to the process AS and enter EL0. Returns when the process exits
 * or faults; the process remains as a zombie until proc_wait / destroy.
 */
long proc_run(Process *p);

/*
 * Duplicate the current process's address space and run the child to
 * completion (nested enter_el0) at |tf|'s ELR / SP_EL0 with x0=0.
 * Returns the child pid to the parent, or -1 on failure.
 */
long proc_fork(TrapFrame *tf);

/*
 * Reap a zombie: copy out exit status, unlink, free the Process.
 * Returns 0 on success, -1 if pid is missing or not a zombie.
 * When |require_child| is set, the zombie must be a child of proc_current.
 */
int proc_wait(uint32_t pid, int *status_out, int require_child);

/*
 * Reap any zombie (optionally only children of proc_current).
 * Returns its pid on success, 0 if none.
 */
uint32_t proc_wait_any(int *status_out, int require_child);

/* Force-unlink and free (destroys a live AS if still present). */
void proc_destroy(Process *p);

/*
 * EL0 EXIT / fault path: record status, free user pages, mark zombie,
 * restore kernel TTBR0, return from enter_el0 / proc_run. Does not return.
 */
__attribute__((noreturn)) void proc_exit_current(int status);

#endif /* DAVEOS_PROCESS_H_ */
