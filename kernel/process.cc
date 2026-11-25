#include "process.h"

#include "board.h"
#include "elf_load.h"
#include "pmm.h"
#include "uaccess.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

Process* Process::current;

namespace {

Process* proc_list;
uint32_t proc_next_id;

void proc_list_insert(Process* p) {
  p->next = proc_list;
  proc_list = p;
}

void proc_list_remove(Process* p) {
  Process** link = &proc_list;
  while (*link != nullptr) {
    if (*link == p) {
      *link = p->next;
      p->next = nullptr;
      return;
    }
    link = &(*link)->next;
  }
}

Process* proc_find(uint32_t pid) {
  for (Process* p = proc_list; p != nullptr; p = p->next) {
    if (p->id == pid) {
      return p;
    }
  }
  return nullptr;
}

int map_user_stack(AddrSpace& as) {
  for (unsigned i = 0; i < USER_STACK_PAGES; i++) {
    void* stack_page = pmm.alloc();
    if (stack_page == nullptr) {
      return -1;
    }
    if (as.map_page(USER_STACK_BASE + static_cast<uintptr_t>(i) * PAGE_SIZE,
                    virt_to_phys(reinterpret_cast<uintptr_t>(stack_page)),
                    VMM_PAGE_RW_EL0) != 0) {
      pmm.free(stack_page);
      return -1;
    }
  }
  return 0;
}

void proc_free_thread_resources(Process* p) {
  if (p == nullptr || p->thread == nullptr) {
    return;
  }
  Thread* t = p->thread;
  if (t->kstack != nullptr) {
    free(t->kstack);
    t->kstack = nullptr;
  }
  t->proc = nullptr;
  t->sp = nullptr;
  t->state = THREAD_UNUSED;
  p->thread = nullptr;
}

void proc_reap(Process* p, int* status_out) {
  if (status_out != nullptr) {
    *status_out = p->exit_status;
  }
  proc_free_thread_resources(p);
  proc_list_remove(p);
  p->as.destroy();
  free(p);
}

void proc_orphan_children(Process* parent) {
  Process* p = proc_list;
  while (p != nullptr) {
    Process* next = p->next;
    if (p->parent == parent) {
      if (p->state == PROC_ZOMBIE) {
        proc_reap(p, nullptr);
      } else {
        p->parent = nullptr;
      }
    }
    p = next;
  }
}

int has_live_child(Process* parent) {
  for (Process* p = proc_list; p != nullptr; p = p->next) {
    if (p->parent == parent && p->state == PROC_LIVE) {
      return 1;
    }
  }
  return 0;
}

TrapFrame* user_init_frame(void* kstack, uint32_t kstack_size, uintptr_t entry,
                           uint64_t arg) {
  uintptr_t top =
      (reinterpret_cast<uintptr_t>(kstack) + kstack_size) & ~(uintptr_t)0xf;
  TrapFrame* f = reinterpret_cast<TrapFrame*>(top - TRAP_FRAME_SIZE);
  memset(f, 0, sizeof(*f));
  f->x[0] = arg;
  f->elr = entry;
  f->spsr = 0; /* EL0t, IRQs enabled */
  return f;
}

int proc_attach_thread(Process* p, TrapFrame* frame, uint64_t user_sp) {
  Thread* t = scheduler.alloc_thread();
  if (t == nullptr) {
    return -1;
  }

  void* kstack = nullptr;
  if (frame == nullptr) {
    kstack = malloc(THREAD_KSTACK_SIZE);
    if (kstack == nullptr) {
      t->state = THREAD_UNUSED;
      return -1;
    }
    frame = user_init_frame(kstack, THREAD_KSTACK_SIZE, p->entry, 0);
  }

  t->name = "user";
  t->priority = static_cast<uint8_t>(PROC_USER_PRIO);
  t->proc = p;
  t->user_sp = user_sp;
  t->kstack = kstack;
  t->kstack_size = kstack != nullptr ? THREAD_KSTACK_SIZE : 0;
  t->sp = frame;
  p->thread = t;
  scheduler.make_ready(t);
  return 0;
}

void proc_wake_waiter(Process* zombie) {
  Process* parent = zombie->parent;
  if (parent == nullptr || parent->wait_thread == nullptr) {
    return;
  }
  if (parent->wait_pid != 0 && parent->wait_pid != zombie->id) {
    return;
  }

  int status = zombie->exit_status;
  uint32_t pid = zombie->id;
  uintptr_t uaddr = parent->wait_status_uaddr;
  Thread* waiter = parent->wait_thread;
  parent->wait_thread = nullptr;
  parent->wait_status_uaddr = 0;
  parent->wait_pid = 0;

  proc_reap(zombie, nullptr);

  if (uaddr != 0) {
    Process* saved = Process::current;
    Process::current = parent;
    if (parent->as.l1 != nullptr) {
      parent->as.activate();
    }
    (void)UAccess::copyout(uaddr, &status, sizeof(status));
    Process::current = saved;
    if (saved != nullptr && saved->as.l1 != nullptr) {
      saved->as.activate();
    } else {
      AddrSpace::activate_kernel();
    }
  }

  if (waiter->sp != nullptr) {
    waiter->sp->x[0] = pid;
  }
  scheduler.wake(waiter);
}

}  // namespace

extern "C" {
uint64_t cpu_get_sp_el0(void);
void cpu_disable_irqs(void);
void cpu_enable_irqs(void);
}

void Process::init() {
  current = nullptr;
  proc_list = nullptr;
  proc_next_id = 1;
}

Process* Process::create_elf(const void* elf_image, size_t elf_len) {
  if (elf_image == nullptr || elf_len == 0) {
    return nullptr;
  }

  Process* p = static_cast<Process*>(malloc(sizeof(Process)));
  if (p == nullptr) {
    return nullptr;
  }
  memset(p, 0, sizeof(*p));
  p->id = proc_next_id++;
  p->state = PROC_LIVE;
  p->parent = nullptr;

  if (p->as.create() != 0) {
    free(p);
    return nullptr;
  }

  uintptr_t entry = 0;
  if (ElfLoader::load(p->as, elf_image, elf_len, &entry) != 0) {
    p->as.destroy();
    free(p);
    return nullptr;
  }

  if (map_user_stack(p->as) != 0) {
    p->as.destroy();
    free(p);
    return nullptr;
  }

  p->entry = entry;
  p->stack_top = USER_STACK_TOP;
  p->exit_status = 0;
  proc_list_insert(p);
  return p;
}

int Process::start() {
  if (state != PROC_LIVE || as.l1 == nullptr || thread != nullptr) {
    return -1;
  }
  return proc_attach_thread(this, nullptr, stack_top);
}

long Process::join(uint32_t pid) {
  for (;;) {
    Process* p = proc_find(pid);
    if (p == nullptr) {
      return -1;
    }
    if (p->state == PROC_ZOMBIE) {
      int status = 0;
      proc_reap(p, &status);
      return status;
    }

    cpu_disable_irqs();
    p = proc_find(pid);
    if (p == nullptr) {
      cpu_enable_irqs();
      return -1;
    }
    if (p->state == PROC_ZOMBIE) {
      cpu_enable_irqs();
      continue;
    }
    p->joiner = scheduler.current;
    scheduler.current->state = THREAD_WAITING;
    thread_block();
    cpu_enable_irqs();
  }
}

long Process::run(Process* p) {
  if (p == nullptr) {
    return -1;
  }
  uint32_t pid = p->id;
  if (p->start() != 0) {
    return -1;
  }
  return join(pid);
}

long Process::fork(TrapFrame* tf) {
  Process* parent = current;
  if (parent == nullptr || parent->state != PROC_LIVE || tf == nullptr ||
      parent->thread == nullptr) {
    return -1;
  }

  Process* child = static_cast<Process*>(malloc(sizeof(Process)));
  if (child == nullptr) {
    return -1;
  }
  memset(child, 0, sizeof(*child));
  child->id = proc_next_id++;
  child->state = PROC_LIVE;
  child->parent = parent;
  child->entry = parent->entry;
  child->stack_top = parent->stack_top;

  if (child->as.clone_from(parent->as) != 0) {
    free(child);
    return -1;
  }
  proc_list_insert(child);

  void* kstack = malloc(THREAD_KSTACK_SIZE);
  if (kstack == nullptr) {
    proc_list_remove(child);
    child->as.destroy();
    free(child);
    return -1;
  }

  uintptr_t top =
      (reinterpret_cast<uintptr_t>(kstack) + THREAD_KSTACK_SIZE) &
      ~(uintptr_t)0xf;
  TrapFrame* cf = reinterpret_cast<TrapFrame*>(top - TRAP_FRAME_SIZE);
  memcpy(cf, tf, sizeof(*cf));
  cf->x[0] = 0; /* fork return value in the child */

  Thread* t = scheduler.alloc_thread();
  if (t == nullptr) {
    free(kstack);
    proc_list_remove(child);
    child->as.destroy();
    free(child);
    return -1;
  }

  t->name = "user";
  t->priority = static_cast<uint8_t>(PROC_USER_PRIO);
  t->proc = child;
  t->user_sp = cpu_get_sp_el0();
  t->kstack = kstack;
  t->kstack_size = THREAD_KSTACK_SIZE;
  t->sp = cf;
  child->thread = t;
  scheduler.make_ready(t);

  return static_cast<long>(child->id);
}

int Process::wait(uint32_t pid, int* status_out, int require_child) {
  Process* p = proc_find(pid);
  if (p == nullptr || p->state != PROC_ZOMBIE) {
    return -1;
  }
  if (require_child && (current == nullptr || p->parent != current)) {
    return -1;
  }
  proc_reap(p, status_out);
  return 0;
}

uint32_t Process::wait_any(int* status_out, int require_child) {
  for (Process* p = proc_list; p != nullptr; p = p->next) {
    if (p->state != PROC_ZOMBIE) {
      continue;
    }
    if (require_child && (current == nullptr || p->parent != current)) {
      continue;
    }
    uint32_t pid = p->id;
    proc_reap(p, status_out);
    return pid;
  }
  return 0;
}

long Process::waitpid_el0(uint32_t pid, uintptr_t status_uaddr) {
  Process* self = current;
  if (self == nullptr) {
    return -1;
  }

  if (pid == 0) {
    int status = 0;
    uint32_t got = wait_any(&status, 1);
    if (got != 0) {
      if (status_uaddr != 0 &&
          UAccess::copyout(status_uaddr, &status, sizeof(status)) != 0) {
        return -1;
      }
      return static_cast<long>(got);
    }
    if (!has_live_child(self)) {
      return -1;
    }
  } else {
    Process* child = proc_find(pid);
    if (child == nullptr || child->parent != self) {
      return -1;
    }
    if (child->state == PROC_ZOMBIE) {
      int status = 0;
      proc_reap(child, &status);
      if (status_uaddr != 0 &&
          UAccess::copyout(status_uaddr, &status, sizeof(status)) != 0) {
        return -1;
      }
      return static_cast<long>(pid);
    }
  }

  self->wait_pid = pid;
  self->wait_status_uaddr = status_uaddr;
  self->wait_thread = scheduler.current;
  scheduler.current->state = THREAD_WAITING;
  return PROC_WAIT_BLOCK;
}

void Process::destroy(Process* p) {
  if (p == nullptr) {
    return;
  }
  if (current == p) {
    AddrSpace::activate_kernel();
    current = nullptr;
  }
  proc_orphan_children(p);
  proc_free_thread_resources(p);
  proc_list_remove(p);
  p->as.destroy();
  free(p);
}

void Process::exit_with(int status) {
  Process* p = this;
  Thread* t = scheduler.current;

  Thread* joiner;

  proc_orphan_children(p);
  p->exit_status = status;
  p->state = PROC_ZOMBIE;
  p->as.destroy();

  joiner = p->joiner;
  p->joiner = nullptr;

  current = nullptr;
  AddrSpace::activate_kernel();

  /* May free p when a parent waitpid is pending. */
  proc_wake_waiter(p);

  if (joiner != nullptr) {
    scheduler.wake(joiner);
  }

  if (t != nullptr) {
    t->proc = nullptr;
    t->state = THREAD_UNUSED;
  }
}
