#include "process.h"

#include "board.h"
#include "el0.h"
#include "elf_load.h"
#include "pmm.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

Process *proc_current;

static Process *proc_list;
static uint32_t proc_next_id;

/* Saved by enter_el0; nested fork saves/restores around the child run. */
extern uint64_t el0_kernel_sp;

uint64_t cpu_get_sp_el0(void);

static void proc_list_insert(Process *p) {
  p->next = proc_list;
  proc_list = p;
}

static void proc_list_remove(Process *p) {
  Process **link = &proc_list;
  while (*link != NULL) {
    if (*link == p) {
      *link = p->next;
      p->next = NULL;
      return;
    }
    link = &(*link)->next;
  }
}

static Process *proc_find(uint32_t pid) {
  for (Process *p = proc_list; p != NULL; p = p->next) {
    if (p->id == pid) {
      return p;
    }
  }
  return NULL;
}

static int map_user_stack(AddrSpace *as) {
  for (unsigned i = 0; i < USER_STACK_PAGES; i++) {
    void *stack_page = pmm_alloc();
    if (stack_page == NULL) {
      return -1;
    }
    if (vmm_map_page(as, USER_STACK_BASE + (uintptr_t)i * PAGE_SIZE,
                     virt_to_phys((uintptr_t)stack_page),
                     VMM_PAGE_RW_EL0) != 0) {
      pmm_free(stack_page);
      return -1;
    }
  }
  return 0;
}

static void proc_reap(Process *p, int *status_out) {
  if (status_out != NULL) {
    *status_out = p->exit_status;
  }
  proc_list_remove(p);
  vmm_destroy(&p->as);
  free(p);
}

static void proc_orphan_children(Process *parent) {
  Process *p = proc_list;
  while (p != NULL) {
    Process *next = p->next;
    if (p->parent == parent) {
      if (p->state == PROC_ZOMBIE) {
        proc_reap(p, NULL);
      } else {
        p->parent = NULL;
      }
    }
    p = next;
  }
}

void proc_init(void) {
  proc_current = NULL;
  proc_list = NULL;
  proc_next_id = 1;
}

Process *proc_create_elf(const void *elf_image, size_t elf_len) {
  if (elf_image == NULL || elf_len == 0) {
    return NULL;
  }

  Process *p = (Process *)malloc(sizeof(Process));
  if (p == NULL) {
    return NULL;
  }
  memset(p, 0, sizeof(*p));
  p->id = proc_next_id++;
  p->state = PROC_LIVE;
  p->parent = NULL;
  p->as.l1 = NULL;

  if (vmm_user_create(&p->as) != 0) {
    free(p);
    return NULL;
  }

  uintptr_t entry = 0;
  if (elf_load_image(&p->as, elf_image, elf_len, &entry) != 0) {
    vmm_destroy(&p->as);
    free(p);
    return NULL;
  }

  if (map_user_stack(&p->as) != 0) {
    vmm_destroy(&p->as);
    free(p);
    return NULL;
  }

  p->entry = entry;
  p->stack_top = USER_STACK_TOP;
  p->exit_status = 0;
  proc_list_insert(p);
  return p;
}

long proc_run(Process *p) {
  if (p == NULL || p->state != PROC_LIVE || p->as.l1 == NULL) {
    return -1;
  }

  proc_current = p;
  vmm_activate(&p->as);
  enter_el0((void (*)(void))(uintptr_t)p->entry,
            (void *)(uintptr_t)p->stack_top, 0);
  return p->exit_status;
}

long proc_fork(TrapFrame *tf) {
  Process *parent = proc_current;
  if (parent == NULL || parent->state != PROC_LIVE || tf == NULL) {
    return -1;
  }

  Process *child = (Process *)malloc(sizeof(Process));
  if (child == NULL) {
    return -1;
  }
  memset(child, 0, sizeof(*child));
  child->id = proc_next_id++;
  child->state = PROC_LIVE;
  child->parent = parent;
  child->entry = parent->entry;
  child->stack_top = parent->stack_top;

  if (vmm_clone(&child->as, &parent->as) != 0) {
    free(child);
    return -1;
  }
  proc_list_insert(child);

  /*
   * No multiprocess scheduling yet: run the child to completion nested
   * inside the parent's fork syscall, then resume the parent with the
   * child pid. Save el0_kernel_sp so the parent's enter_el0 frame stays
   * valid when the child later calls el0_resume_kernel.
   */
  uint64_t saved_ksp = el0_kernel_sp;
  uintptr_t user_sp = (uintptr_t)cpu_get_sp_el0();

  proc_current = child;
  vmm_activate(&child->as);
  enter_el0((void (*)(void))(uintptr_t)tf->elr, (void *)user_sp, 0);

  el0_kernel_sp = saved_ksp;
  proc_current = parent;
  vmm_activate(&parent->as);

  return (long)child->id;
}

int proc_wait(uint32_t pid, int *status_out, int require_child) {
  Process *p = proc_find(pid);
  if (p == NULL || p->state != PROC_ZOMBIE) {
    return -1;
  }
  if (require_child && (proc_current == NULL || p->parent != proc_current)) {
    return -1;
  }
  proc_reap(p, status_out);
  return 0;
}

uint32_t proc_wait_any(int *status_out, int require_child) {
  for (Process *p = proc_list; p != NULL; p = p->next) {
    if (p->state != PROC_ZOMBIE) {
      continue;
    }
    if (require_child &&
        (proc_current == NULL || p->parent != proc_current)) {
      continue;
    }
    uint32_t pid = p->id;
    proc_reap(p, status_out);
    return pid;
  }
  return 0;
}

void proc_destroy(Process *p) {
  if (p == NULL) {
    return;
  }
  if (proc_current == p) {
    vmm_activate_kernel();
    proc_current = NULL;
  }
  proc_orphan_children(p);
  proc_list_remove(p);
  vmm_destroy(&p->as);
  free(p);
}

void proc_exit_current(int status) {
  Process *p = proc_current;
  if (p != NULL) {
    proc_orphan_children(p);
    p->exit_status = status;
    p->state = PROC_ZOMBIE;
    vmm_activate_kernel();
    vmm_destroy(&p->as);
    proc_current = NULL;
  } else {
    vmm_activate_kernel();
  }
  el0_resume_kernel();
}
