#include "process.h"

#include "board.h"
#include "daveos_syscalls.h"
#include "elf_load.h"
#include "pmm.h"
#include "signal.h"
#include "uaccess.h"
#include "userimg.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <utility>

Process* Process::current;

namespace {

/*
 * Global C++ constructors do not run from boot.S, so the map is heap-
 * allocated in Process::init() rather than living as a static object.
 */
std::unordered_map<uint32_t, Process*>* proc_by_id;
uint32_t proc_next_id;

void proc_delete(Process* p) { delete p; }

uint32_t proc_alloc_id() {
  const size_t live = proc_by_id->size();
  for (size_t n = 0; n <= live; n++) {
    uint32_t id = proc_next_id++;
    if (proc_next_id == 0) {
      proc_next_id = 1;
    }
    if (id != 0 && proc_by_id->find(id) == proc_by_id->end()) {
      return id;
    }
  }
  return 0;
}

void proc_table_insert(Process* p) {
  (*proc_by_id)[p->id] = p;
}

void proc_table_remove(Process* p) {
  proc_by_id->erase(p->id);
}

Process* proc_find(uint32_t pid) {
  if (pid == 0 || proc_by_id == nullptr) {
    return nullptr;
  }
  auto it = proc_by_id->find(pid);
  if (it == proc_by_id->end()) {
    return nullptr;
  }
  return it->second;
}

void children_insert(Process* parent, Process* child) {
  if (parent == nullptr) {
    return;
  }
  child->sibling = parent->children;
  parent->children = child;
}

void children_remove(Process* parent, Process* child) {
  if (parent == nullptr) {
    return;
  }
  Process** link = &parent->children;
  while (*link != nullptr) {
    if (*link == child) {
      *link = child->sibling;
      child->sibling = nullptr;
      return;
    }
    link = &(*link)->sibling;
  }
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

/* Shared-layout RX stub so handlers can RET into SIGRETURN (stack is UXN). */
int map_user_sigtramp(AddrSpace& as) {
  void* page = pmm.alloc();
  if (page == nullptr) {
    return -1;
  }
  memset(page, 0, PAGE_SIZE);
  auto* code = static_cast<uint32_t*>(page);
  code[0] = 0xD28019D0u; /* movz x16, #206 (SIGRETURN) */
  code[1] = 0xD4000001u; /* svc #0 */
  /* D-cache write must be visible to I-fetch on the user VA. */
  __asm__ __volatile__("dsb sy\n\tic iallu\n\tdsb sy\n\tisb" : : : "memory");
  if (as.map_page(USER_SIGTRAMP_BASE,
                  virt_to_phys(reinterpret_cast<uintptr_t>(page)),
                  VMM_PAGE_RX_EL0) != 0) {
    pmm.free(page);
    return -1;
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
  t->kstack_size = 0;
  p->thread = nullptr;
  /*
   * Still running (reaped from exit_with before block_switch): mark UNUSED
   * so reclaim_unused returns the TCB after the switch. Otherwise free now.
   */
  if (t == scheduler.current) {
    t->proc = nullptr;
    t->sp = nullptr;
    t->state = THREAD_UNUSED;
  } else {
    scheduler.free_thread(t);
  }
}

void proc_reap(Process* p, int* status_out) {
  if (status_out != nullptr) {
    *status_out = p->exit_status;
  }
  children_remove(p->parent, p);
  p->parent = nullptr;
  proc_free_thread_resources(p);
  proc_table_remove(p);
  p->fds.clear();
  p->as.destroy();
  proc_delete(p);
}

void proc_orphan_children(Process* parent) {
  Process* p = parent->children;
  parent->children = nullptr;
  while (p != nullptr) {
    Process* next = p->sibling;
    p->sibling = nullptr;
    p->parent = nullptr;
    if (p->state == PROC_ZOMBIE) {
      proc_reap(p, nullptr);
    }
    p = next;
  }
}

int has_live_child(Process* parent) {
  for (Process* p = parent->children; p != nullptr; p = p->sibling) {
    if (p->state == PROC_LIVE) {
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
      scheduler.free_thread(t);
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
void cpu_set_sp_el0(uint64_t sp);
void cpu_disable_irqs(void);
void cpu_enable_irqs(void);
}

void Process::init() {
  current = nullptr;
  proc_by_id = new std::unordered_map<uint32_t, Process*>();
  proc_next_id = 1;
}

Process* Process::create_elf(const void* elf_image, size_t elf_len) {
  if (elf_image == nullptr || elf_len == 0) {
    return nullptr;
  }

  uint32_t id = proc_alloc_id();
  if (id == 0) {
    return nullptr;
  }

  Process* p = new (std::nothrow) Process{};
  if (p == nullptr) {
    return nullptr;
  }
  p->id = id;
  p->state = PROC_LIVE;

  if (p->as.create() != 0) {
    proc_delete(p);
    return nullptr;
  }

  ElfLoader elf(elf_image, elf_len);
  if (!elf.valid() || elf.load_into(p->as) != 0) {
    p->as.destroy();
    proc_delete(p);
    return nullptr;
  }

  if (map_user_stack(p->as) != 0 || map_user_sigtramp(p->as) != 0) {
    p->as.destroy();
    proc_delete(p);
    return nullptr;
  }

  p->entry = elf.entry();
  p->stack_top = USER_STACK_TOP;
  p->brk_start = USER_HEAP_BASE;
  p->brk_cur = USER_HEAP_BASE;
  p->mmap_next = USER_MMAP_BASE;
  p->exit_status = 0;
  if (p->fds.init_stdio() != 0) {
    p->as.destroy();
    proc_delete(p);
    return nullptr;
  }
  proc_table_insert(p);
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

  uint32_t id = proc_alloc_id();
  if (id == 0) {
    return -1;
  }

  Process* child = new (std::nothrow) Process{};
  if (child == nullptr) {
    return -1;
  }
  child->id = id;
  child->state = PROC_LIVE;
  child->parent = parent;
  child->entry = parent->entry;
  child->stack_top = parent->stack_top;
  child->brk_start = parent->brk_start;
  child->brk_cur = parent->brk_cur;
  child->mmap_next = parent->mmap_next;
  memcpy(child->sig_handler, parent->sig_handler, sizeof(child->sig_handler));
  child->sig_pending = 0;

  if (child->as.clone_from(parent->as) != 0) {
    proc_delete(child);
    return -1;
  }
  if (child->fds.clone_from(parent->fds) != 0) {
    child->as.destroy();
    proc_delete(child);
    return -1;
  }
  proc_table_insert(child);
  children_insert(parent, child);

  void* kstack = malloc(THREAD_KSTACK_SIZE);
  if (kstack == nullptr) {
    children_remove(parent, child);
    proc_table_remove(child);
    child->fds.clear();
    child->as.destroy();
    proc_delete(child);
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
    children_remove(parent, child);
    proc_table_remove(child);
    child->fds.clear();
    child->as.destroy();
    proc_delete(child);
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

long Process::exec(const char* name, TrapFrame* tf) {
  if (state != PROC_LIVE || thread == nullptr || tf == nullptr ||
      name == nullptr) {
    return -1;
  }

  const UserImage* img = UserImages::find(name);
  if (img == nullptr) {
    return -1;
  }

  AddrSpace neu;
  if (neu.create() != 0) {
    return -1;
  }

  ElfLoader elf(img->data, img->len);
  if (!elf.valid() || elf.load_into(neu) != 0) {
    neu.destroy();
    return -1;
  }
  if (map_user_stack(neu) != 0 || map_user_sigtramp(neu) != 0) {
    neu.destroy();
    return -1;
  }

  uintptr_t new_entry = elf.entry();
  as.take_from(neu);
  entry = new_entry;
  stack_top = USER_STACK_TOP;
  brk_start = USER_HEAP_BASE;
  brk_cur = USER_HEAP_BASE;
  mmap_next = USER_MMAP_BASE;
  memset(sig_handler, 0, sizeof(sig_handler));
  sig_pending = 0;

  memset(tf, 0, sizeof(*tf));
  tf->elr = new_entry;
  tf->spsr = 0; /* EL0t */

  thread->user_sp = stack_top;
  thread->sp = tf;
  cpu_set_sp_el0(stack_top);
  as.activate();
  return 0;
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
  if (require_child) {
    if (current == nullptr) {
      return 0;
    }
    for (Process* p = current->children; p != nullptr; p = p->sibling) {
      if (p->state == PROC_ZOMBIE) {
        uint32_t pid = p->id;
        proc_reap(p, status_out);
        return pid;
      }
    }
    return 0;
  }

  for (auto it = proc_by_id->begin(); it != proc_by_id->end(); ++it) {
    Process* p = it->second;
    if (p->state == PROC_ZOMBIE) {
      uint32_t pid = p->id;
      proc_reap(p, status_out);
      return pid;
    }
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
  children_remove(p->parent, p);
  p->parent = nullptr;
  proc_free_thread_resources(p);
  proc_table_remove(p);
  p->fds.clear();
  p->as.destroy();
  proc_delete(p);
}

void Process::exit_with(int status) {
  Process* p = this;
  Thread* t = scheduler.current;

  Thread* joiner;

  if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
    (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
  }

  proc_orphan_children(p);
  p->sig_pending = 0;
  p->exit_status = status;
  p->state = PROC_ZOMBIE;
  p->fds.clear();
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
    /* Hold the TCB until reap (or UNUSED if reap already ran above). */
    if (t->state != THREAD_UNUSED) {
      t->state = THREAD_DEAD;
    }
  }
}

namespace {

void terminate_other(Process* p, int sig) {
  Thread* t = p->thread;
  Thread* joiner = p->joiner;
  p->joiner = nullptr;
  p->sig_pending = 0;
  p->exit_status = PROC_EXIT_SIGNAL(sig);
  p->state = PROC_ZOMBIE;
  p->fds.clear();
  p->as.destroy();

  if (t != nullptr) {
    scheduler.unsched(t);
    if (t->state != THREAD_UNUSED && t->state != THREAD_DEAD) {
      t->state = THREAD_DEAD;
    }
  }

  proc_wake_waiter(p);
  if (joiner != nullptr) {
    scheduler.wake(joiner);
  }
}

}  // namespace

long Process::kill(uint32_t pid, int sig) {
  if (!daveos_sig_valid(sig)) {
    return -1;
  }
  Process* p = proc_find(pid);
  if (p == nullptr || p->state != PROC_LIVE) {
    return -1;
  }

  uint64_t handler = p->sig_handler[sig];
  if (sig != DAVEOS_SIGKILL &&
      (handler == DAVEOS_SIG_IGN ||
       (handler == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig)))) {
    return 0;
  }

  p->sig_pending |= (1u << sig);

  bool force_fatal =
      sig == DAVEOS_SIGKILL ||
      (handler == DAVEOS_SIG_DFL && !daveos_sig_default_ignore(sig));

  if (!force_fatal) {
    /* Caught (or self): deliver_signals builds a frame / terminates later. */
    return 0;
  }

  if (p == current) {
    return 0;
  }

  if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
    (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
  }
  proc_orphan_children(p);
  terminate_other(p, sig);
  return 0;
}

int Process::deliver_signals(TrapFrame* tf) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || p->sig_pending == 0 ||
      tf == nullptr || scheduler.current == nullptr) {
    return SIG_DELIVER_NONE;
  }

  /* Snapshot pending; keep |p| live across the scan (DaveCC regalloc). */
  uint32_t pending = p->sig_pending;
  int chosen = 0;
  uint64_t handler = DAVEOS_SIG_DFL;

  if ((pending & (1u << DAVEOS_SIGKILL)) != 0) {
    chosen = DAVEOS_SIGKILL;
    handler = DAVEOS_SIG_DFL;
  } else {
    int sig = 1;
    while (sig < DAVEOS_NSIG) {
      uint32_t bit = 1u << static_cast<unsigned>(sig);
      if ((pending & bit) != 0) {
        uint64_t h = p->sig_handler[sig];
        if (h == DAVEOS_SIG_IGN ||
            (h == DAVEOS_SIG_DFL && sig == DAVEOS_SIGCHLD)) {
          p->sig_pending = p->sig_pending & ~bit;
        } else {
          chosen = sig;
          handler = h;
          break;
        }
      }
      sig++;
    }
  }

  if (chosen == 0) {
    return SIG_DELIVER_NONE;
  }

  p->sig_pending =
      p->sig_pending & ~(1u << static_cast<unsigned>(chosen));

  if (chosen == DAVEOS_SIGKILL || handler == DAVEOS_SIG_DFL ||
      handler == DAVEOS_SIG_IGN) {
    p->exit_with(PROC_EXIT_SIGNAL(chosen));
    return SIG_DELIVER_EXITED;
  }

  uintptr_t usp = cpu_get_sp_el0();
  usp &= ~static_cast<uintptr_t>(0xfu);
  if (usp < sizeof(SigFrame)) {
    p->exit_with(PROC_EXIT_SIGNAL(chosen));
    return SIG_DELIVER_EXITED;
  }
  uintptr_t frame_usp = usp - sizeof(SigFrame);

  SigFrame frame{};
  int i = 0;
  while (i < 31) {
    frame.x[i] = tf->x[i];
    i++;
  }
  frame.elr = tf->elr;
  frame.spsr = tf->spsr;
  frame.usp = usp;
  frame.sig = chosen;
  frame.magic = SIGFRAME_MAGIC;

  if (UAccess::copyout(frame_usp, &frame, sizeof(frame)) != 0) {
    p->exit_with(PROC_EXIT_SIGNAL(chosen));
    return SIG_DELIVER_EXITED;
  }

  cpu_set_sp_el0(frame_usp);
  scheduler.current->user_sp = frame_usp;

  memset(tf->x, 0, sizeof(tf->x));
  tf->x[0] = static_cast<uint64_t>(chosen);
  tf->x[30] = USER_SIGTRAMP_BASE; /* LR -> RX sigreturn trampoline */
  tf->elr = handler;
  tf->spsr = 0; /* EL0t */
  return SIG_DELIVER_HANDLED;
}

long Process::sigaction(int sig, uintptr_t act_uaddr, uintptr_t old_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || !daveos_sig_valid(sig) ||
      sig == DAVEOS_SIGKILL) {
    return -1;
  }

  if (old_uaddr != 0) {
    DaveSigaction old{};
    old.sa_handler = p->sig_handler[sig];
    if (UAccess::copyout(old_uaddr, &old, sizeof(old)) != 0) {
      return -1;
    }
  }

  if (act_uaddr != 0) {
    DaveSigaction act{};
    if (UAccess::copyin(&act, act_uaddr, sizeof(act)) != 0) {
      return -1;
    }
    p->sig_handler[sig] = act.sa_handler;
  }
  return 0;
}

long Process::sigreturn(TrapFrame* tf) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || tf == nullptr ||
      scheduler.current == nullptr) {
    return -1;
  }

  uintptr_t frame_usp = cpu_get_sp_el0();
  SigFrame frame{};
  if (UAccess::copyin(&frame, frame_usp, sizeof(frame)) != 0) {
    return -1;
  }
  if (frame.magic != SIGFRAME_MAGIC) {
    return -1;
  }

  for (int i = 0; i < 31; i++) {
    tf->x[i] = frame.x[i];
  }
  tf->elr = frame.elr;
  tf->spsr = frame.spsr;
  cpu_set_sp_el0(frame.usp);
  scheduler.current->user_sp = frame.usp;
  /* Do not overwrite x0 with a syscall result — restored already. */
  return 0;
}

namespace {

uintptr_t page_align_up(uintptr_t value) {
  return (value + PAGE_SIZE - 1u) & ~(uintptr_t)(PAGE_SIZE - 1u);
}

unsigned prot_to_flags(int prot) {
  if ((prot & DAVEOS_PROT_WRITE) != 0) {
    return VMM_PAGE_RW_EL0;
  }
  if ((prot & DAVEOS_PROT_EXEC) != 0) {
    return VMM_PAGE_RX_EL0;
  }
  if ((prot & DAVEOS_PROT_READ) != 0) {
    return VMM_PAGE_R_EL0;
  }
  return 0;
}

}  // namespace

long Process::brk(uintptr_t new_brk) {
  if (state != PROC_LIVE) {
    return -1;
  }
  if (new_brk == 0) {
    return static_cast<long>(brk_cur);
  }
  if (new_brk < brk_start || new_brk > USER_HEAP_MAX) {
    return -1;
  }

  uintptr_t old_page = page_align_up(brk_cur);
  uintptr_t new_page = page_align_up(new_brk);

  if (new_page > old_page) {
    if (as.map_anon(old_page, new_page - old_page, VMM_PAGE_RW_EL0) != 0) {
      return -1;
    }
  } else if (new_page < old_page) {
    as.unmap_range(new_page, old_page - new_page);
  }

  brk_cur = new_brk;
  return static_cast<long>(brk_cur);
}

long Process::mmap(uintptr_t addr, size_t len, int prot, int flags) {
  if (state != PROC_LIVE || len == 0) {
    return -1;
  }
  if ((flags & DAVEOS_MAP_ANONYMOUS) == 0) {
    return -1; /* file-backed mmap not supported yet */
  }

  size_t map_len = page_align_up(len);
  unsigned vflags = prot_to_flags(prot);
  if (vflags == 0) {
    return -1;
  }

  uintptr_t va;
  if ((flags & DAVEOS_MAP_FIXED) != 0) {
    if (addr == 0 || (addr & (PAGE_SIZE - 1u)) != 0) {
      return -1;
    }
    va = addr;
    if (va < USER_MMAP_BASE || va + map_len > USER_MMAP_END ||
        va + map_len < va) {
      return -1;
    }
    as.unmap_range(va, map_len);
  } else {
    va = page_align_up(mmap_next);
    if (va < USER_MMAP_BASE) {
      va = USER_MMAP_BASE;
    }
    if (va + map_len > USER_MMAP_END || va + map_len < va) {
      return -1;
    }
  }

  if (as.map_anon(va, map_len, vflags) != 0) {
    return -1;
  }
  if ((flags & DAVEOS_MAP_FIXED) == 0) {
    mmap_next = va + map_len;
  }
  return static_cast<long>(va);
}

long Process::munmap(uintptr_t addr, size_t len) {
  if (state != PROC_LIVE || len == 0) {
    return -1;
  }
  if ((addr & (PAGE_SIZE - 1u)) != 0) {
    return -1;
  }
  size_t map_len = page_align_up(len);
  if (addr + map_len < addr) {
    return -1;
  }
  as.unmap_range(addr, map_len);
  return 0;
}
