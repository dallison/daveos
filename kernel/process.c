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
  /* AS should already be gone for zombies; destroy is a no-op then. */
  vmm_destroy(&p->as);
  free(p);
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
  /* Process is a zombie here; caller must proc_wait / proc_destroy. */
  return p->exit_status;
}

int proc_wait(uint32_t pid, int *status_out) {
  Process *p = proc_find(pid);
  if (p == NULL || p->state != PROC_ZOMBIE) {
    return -1;
  }
  proc_reap(p, status_out);
  return 0;
}

uint32_t proc_wait_any(int *status_out) {
  for (Process *p = proc_list; p != NULL; p = p->next) {
    if (p->state == PROC_ZOMBIE) {
      uint32_t pid = p->id;
      proc_reap(p, status_out);
      return pid;
    }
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
  proc_list_remove(p);
  vmm_destroy(&p->as);
  free(p);
}

void proc_exit_current(int status) {
  Process *p = proc_current;
  if (p != NULL) {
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
