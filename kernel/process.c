#include "process.h"

#include "el0.h"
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

void proc_init(void) {
  proc_current = NULL;
  proc_list = NULL;
  proc_next_id = 1;
}

Process *proc_create(const void *image, unsigned image_len) {
  if (image == NULL || image_len == 0 || image_len > PAGE_SIZE) {
    return NULL;
  }

  Process *p = (Process *)malloc(sizeof(Process));
  if (p == NULL) {
    return NULL;
  }
  memset(p, 0, sizeof(*p));
  p->id = proc_next_id++;
  p->as.l1 = NULL;

  if (vmm_user_create(&p->as) != 0) {
    free(p);
    return NULL;
  }

  void *code = pmm_alloc();
  if (code == NULL) {
    vmm_destroy(&p->as);
    free(p);
    return NULL;
  }
  memcpy(code, image, image_len);
  __asm__ __volatile__("dsb sy\n\tic iallu\n\tdsb sy\n\tisb" ::: "memory");
  if (vmm_map_page(&p->as, USER_CODE_BASE, (uintptr_t)code, VMM_PAGE_RX_EL0) !=
      0) {
    pmm_free(code);
    vmm_destroy(&p->as);
    free(p);
    return NULL;
  }

  for (unsigned i = 0; i < USER_STACK_PAGES; i++) {
    void *stack_page = pmm_alloc();
    if (stack_page == NULL) {
      vmm_destroy(&p->as);
      free(p);
      return NULL;
    }
    if (vmm_map_page(&p->as, USER_STACK_BASE + (uintptr_t)i * PAGE_SIZE,
                     (uintptr_t)stack_page, VMM_PAGE_RW_EL0) != 0) {
      pmm_free(stack_page);
      vmm_destroy(&p->as);
      free(p);
      return NULL;
    }
  }

  p->entry = USER_CODE_BASE;
  p->stack_top = USER_STACK_TOP;
  p->exit_status = 0;
  proc_list_insert(p);
  return p;
}

long proc_run(Process *p) {
  if (p == NULL || p->as.l1 == NULL) {
    return -1;
  }

  proc_current = p;
  vmm_activate(&p->as);
  enter_el0((void (*)(void))(uintptr_t)p->entry,
            (void *)(uintptr_t)p->stack_top, 0);
  /* proc_exit_current cleared proc_current and destroyed the AS. */
  long status = p->exit_status;
  proc_destroy(p);
  return status;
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
    vmm_activate_kernel();
    vmm_destroy(&p->as);
    proc_current = NULL;
    /* Node stays on the list until proc_run calls proc_destroy. */
  } else {
    vmm_activate_kernel();
  }
  el0_resume_kernel();
}
