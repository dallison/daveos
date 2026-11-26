#include "process.h"

#include "board.h"
#include "cpu.h"
#include "daveos_syscalls.h"
#include "elf_load.h"
#include "irqsave.h"
#include "kresult.h"
#include "pmm.h"
#include "rlimit.h"
#include "signal.h"
#include "uaccess.h"
#include "vfs.h"

static_assert(PROC_MAX == DAVEOS_RLIMIT_NPROC_MAX);

#include <inplace_vector>
#include <memory>
#include <new>
#include <span>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <utility>
#include <vector>

Process* Process::current;

void Process::init_rlimits() {
  rlimit_defaults(rlimits);
  fds.set_nofile(static_cast<size_t>(rlimits[DAVEOS_RLIMIT_NOFILE].soft));
}

namespace {

/*
 * Global C++ constructors do not run from boot.S, so the table is heap-
 * allocated in Process::init(). Capacity is PROC_MAX; pid N is slot N-1
 * (FdTable-style dense slots with nullable unique_ptr holes).
 * Process::current / parent links are non-owning observers.
 */
using ProcTable = std::inplace_vector<std::unique_ptr<Process>, PROC_MAX>;
ProcTable* proc_table;

size_t proc_live_count() {
  IrqSave lock;
  if (proc_table == nullptr) {
    return 0;
  }
  size_t n = 0;
  for (size_t i = 0; i < proc_table->size(); i++) {
    if ((*proc_table)[i]) {
      n++;
    }
  }
  return n;
}

uint32_t proc_alloc_id() {
  IrqSave lock;
  contract_assert(proc_table != nullptr);
  for (size_t i = 0; i < proc_table->size(); i++) {
    if (!(*proc_table)[i]) {
      return static_cast<uint32_t>(i + 1);
    }
  }
  if (proc_table->size() >= PROC_MAX) {
    return 0;
  }
  /* Slot will be emplaced on insert. */
  return static_cast<uint32_t>(proc_table->size() + 1);
}

void proc_table_insert(std::unique_ptr<Process> p) {
  IrqSave lock;
  contract_assert(proc_table != nullptr);
  contract_assert(p != nullptr);
  const size_t idx = static_cast<size_t>(p->id) - 1u;
  contract_assert(p->id != 0 && idx < PROC_MAX);
  while (proc_table->size() <= idx) {
    contract_assert(proc_table->try_emplace_back().has_value());
  }
  contract_assert(!(*proc_table)[idx]);
  (*proc_table)[idx] = std::move(p);
}

void proc_table_remove(Process* p) {
  IrqSave lock;
  contract_assert(proc_table != nullptr);
  contract_assert(p != nullptr);
  const size_t idx = static_cast<size_t>(p->id) - 1u;
  contract_assert(p->id != 0 && idx < proc_table->size());
  contract_assert((*proc_table)[idx].get() == p);
  (*proc_table)[idx].reset();
}

Process* proc_find(uint32_t pid) {
  IrqSave lock;
  if (pid == 0 || proc_table == nullptr ||
      static_cast<size_t>(pid) > proc_table->size()) {
    return nullptr;
  }
  return (*proc_table)[static_cast<size_t>(pid) - 1u].get();
}

void children_insert(Process* parent, Process* child) {
  IrqSave lock;
  if (parent == nullptr) {
    return;
  }
  child->sibling = parent->children;
  parent->children = child;
}

void children_remove(Process* parent, Process* child) {
  IrqSave lock;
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

/* Initial stack pages; further growth is demand-mapped on fault. */
KStatus map_user_stack(AddrSpace& as, size_t pages = USER_STACK_INIT_PAGES) {
  if (pages == 0 || pages > USER_STACK_MAX / PAGE_SIZE) {
    return kerr(KError::Inval);
  }
  return as.map_anon(USER_STACK_TOP - PAGE_SIZE * pages, PAGE_SIZE * pages,
                     VMM_PAGE_RW_EL0);
}

constexpr size_t k_exec_max_args = 64;
constexpr size_t k_exec_max_env = 64;
constexpr size_t k_exec_max_str = 4096;

KStatus copy_user_strvec(uintptr_t uaddr, size_t max_n,
                         std::vector<std::string>* out) {
  out->clear();
  if (uaddr == 0) {
    return kok();
  }
  for (size_t i = 0; i < max_n; i++) {
    uintptr_t p = 0;
    if (!UAccess::copyin(&p, uaddr + i * sizeof(uintptr_t), sizeof(p))) {
      return kerr(KError::Fault);
    }
    if (p == 0) {
      return kok();
    }
    char buf[k_exec_max_str];
    if (!UAccess::copyinstr(buf, p, sizeof(buf))) {
      return kerr(KError::Fault);
    }
    out->emplace_back(buf);
  }
  return kerr(KError::Inval); /* too many entries */
}

/*
 * Build Linux-style argc/argv/envp on the current process stack.
 * Requires Process::current->as to be the target address space.
 * Returns the new SP (points at argc).
 */
KResult<uintptr_t> write_exec_stack(const std::vector<std::string>& argv,
                                    const std::vector<std::string>& envp) {
  size_t str_bytes = 0;
  for (const auto& s : argv) {
    str_bytes += s.size() + 1;
  }
  for (const auto& s : envp) {
    str_bytes += s.size() + 1;
  }
  size_t ptr_words = 1 + argv.size() + 1 + envp.size() + 1;
  size_t ptr_bytes = ptr_words * sizeof(uint64_t);
  size_t str_aligned = (str_bytes + 15u) & ~static_cast<size_t>(15u);
  size_t total = str_aligned + ptr_bytes;
  total = (total + 15u) & ~static_cast<size_t>(15u);

  size_t pages = (total + PAGE_SIZE - 1) / PAGE_SIZE;
  if (pages == 0) {
    pages = 1;
  }
  if (pages > USER_STACK_MAX / PAGE_SIZE) {
    return kerr_t<uintptr_t>(KError::Nomem);
  }

  /* Stack pages must already be mapped by the caller for |pages|. */
  uintptr_t sp = USER_STACK_TOP - total;
  uintptr_t str_cur = USER_STACK_TOP;
  std::vector<uintptr_t> argv_addrs;
  std::vector<uintptr_t> env_addrs;
  argv_addrs.reserve(argv.size());
  env_addrs.reserve(envp.size());

  for (const auto& s : argv) {
    size_t n = s.size() + 1;
    str_cur -= n;
    if (!UAccess::copyout(str_cur, s.c_str(), n)) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    argv_addrs.push_back(str_cur);
  }
  for (const auto& s : envp) {
    size_t n = s.size() + 1;
    str_cur -= n;
    if (!UAccess::copyout(str_cur, s.c_str(), n)) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    env_addrs.push_back(str_cur);
  }

  uintptr_t p = sp;
  uint64_t argc = static_cast<uint64_t>(argv.size());
  if (!UAccess::copyout(p, &argc, sizeof(argc))) {
    return kerr_t<uintptr_t>(KError::Fault);
  }
  p += sizeof(argc);
  for (uintptr_t a : argv_addrs) {
    if (!UAccess::copyout(p, &a, sizeof(a))) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    p += sizeof(a);
  }
  uint64_t z = 0;
  if (!UAccess::copyout(p, &z, sizeof(z))) {
    return kerr_t<uintptr_t>(KError::Fault);
  }
  p += sizeof(z);
  for (uintptr_t a : env_addrs) {
    if (!UAccess::copyout(p, &a, sizeof(a))) {
      return kerr_t<uintptr_t>(KError::Fault);
    }
    p += sizeof(a);
  }
  if (!UAccess::copyout(p, &z, sizeof(z))) {
    return kerr_t<uintptr_t>(KError::Fault);
  }
  return sp;
}

void set_proc_name(Process* p, const char* path) {
  if (p == nullptr) {
    return;
  }
  const char* base = path;
  if (path != nullptr) {
    for (const char* s = path; *s != '\0'; s++) {
      if (*s == '/') {
        base = s + 1;
      }
    }
  }
  if (base == nullptr || base[0] == '\0') {
    base = "user";
  }
  size_t n = 0;
  while (n + 1 < sizeof(p->name) && base[n] != '\0') {
    p->name[n] = base[n];
    n++;
  }
  p->name[n] = '\0';
}

size_t exec_stack_pages(const std::vector<std::string>& argv,
                        const std::vector<std::string>& envp) {
  size_t str_bytes = 0;
  for (const auto& s : argv) {
    str_bytes += s.size() + 1;
  }
  for (const auto& s : envp) {
    str_bytes += s.size() + 1;
  }
  size_t ptr_bytes =
      (1 + argv.size() + 1 + envp.size() + 1) * sizeof(uint64_t);
  size_t total = ((str_bytes + 15u) & ~static_cast<size_t>(15u)) + ptr_bytes;
  total = (total + 15u) & ~static_cast<size_t>(15u);
  size_t pages = (total + PAGE_SIZE - 1) / PAGE_SIZE;
  return pages == 0 ? 1 : pages;
}

/* Shared-layout RX stub so handlers can RET into SIGRETURN (stack is UXN). */
KStatus map_user_sigtramp(AddrSpace& as) {
  auto page = pmm.alloc();
  if (!page) {
    return kerr(KError::Nomem);
  }
  auto* code = static_cast<uint32_t*>(*page);
  code[0] = 0xD28019D0u; /* movz x16, #206 (SIGRETURN) */
  code[1] = 0xD4000001u; /* svc #0 */
  /* D-cache write must be visible to I-fetch on the user VA. */
  __asm__ __volatile__("dsb sy\n\tic iallu\n\tdsb sy\n\tisb" : : : "memory");
  if (auto st = as.map_page(USER_SIGTRAMP_BASE,
                            virt_to_phys(reinterpret_cast<uintptr_t>(*page)),
                            VMM_PAGE_RX_EL0);
      !st) {
    pmm.free(*page);
    return st;
  }
  return kok();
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
  p->fds.clear();
  p->as.destroy();
  /* Erase deletes the Process via unique_ptr. */
  proc_table_remove(p);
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
  t->base_priority = static_cast<uint8_t>(PROC_USER_PRIO);
  t->proc = p;
  t->user_sp = user_sp;
  t->kstack = kstack;
  t->kstack_size = kstack != nullptr ? THREAD_KSTACK_SIZE : 0;
  t->waiting_mutex = nullptr;
  t->mutex_wait_next = nullptr;
  t->sp = frame;
  p->thread = t;
  scheduler.make_ready(t);
  return 0;
}

void proc_wake_waiter(Process* zombie) {
  Process* parent = zombie->parent;
  int status = 0;
  uint32_t pid = 0;
  uintptr_t uaddr = 0;
  Thread* waiter = nullptr;
  {
    IrqSave lock;
    if (parent == nullptr || parent->wait_thread == nullptr) {
      return;
    }
    if (parent->wait_pid != 0 && parent->wait_pid != zombie->id) {
      return;
    }

    status = zombie->exit_status;
    pid = zombie->id;
    uaddr = parent->wait_status_uaddr;
    waiter = parent->wait_thread;
    parent->wait_thread = nullptr;
    parent->wait_status_uaddr = 0;
    parent->wait_pid = 0;
  }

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

void Process::init() {
  current = nullptr;
  proc_table = new ProcTable();
}

Process* Process::create_elf(const void* elf_image, size_t elf_len) {
  uint32_t id = proc_alloc_id();
  if (id == 0) {
    return nullptr;
  }

  auto owned = std::unique_ptr<Process>(new (std::nothrow) Process{});
  if (!owned) {
    return nullptr;
  }
  Process* p = owned.get();
  p->id = id;
  p->state = PROC_LIVE;
  p->init_rlimits();
  set_proc_name(p, "user");

  if (!p->as.create()) {
    return nullptr;
  }

  ElfLoader elf(elf_image, elf_len);
  if (!elf.valid() || !elf.load_into(p->as)) {
    p->as.destroy();
    return nullptr;
  }

  if (!map_user_stack(p->as) || !map_user_sigtramp(p->as)) {
    p->as.destroy();
    return nullptr;
  }

  p->entry = elf.entry();
  p->brk_start = USER_HEAP_BASE;
  p->brk_cur = USER_HEAP_BASE;
  p->mmap_next = USER_MMAP_BASE;
  p->exit_status = 0;
  if (!p->fds.init_stdio()) {
    p->as.destroy();
    return nullptr;
  }

  /* argc=0 / empty argv/env so crt0 can read the stack safely. */
  Process* saved = current;
  current = p;
  p->as.activate();
  auto sp = write_exec_stack({}, {});
  current = saved;
  if (saved != nullptr && saved->as.l1 != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  if (!sp) {
    p->as.destroy();
    return nullptr;
  }
  p->stack_top = *sp;

  proc_table_insert(std::move(owned));
  return p;
}

KStatus Process::start() {
  if (state != PROC_LIVE || as.l1 == nullptr || thread != nullptr) {
    return kerr(KError::Inval);
  }
  if (proc_attach_thread(this, nullptr, stack_top) != 0) {
    return kerr(KError::Nomem);
  }
  return kok();
}

int64_t Process::join(uint32_t pid) {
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

    {
      IrqSave lock;
      p = proc_find(pid);
      if (p == nullptr) {
        return -1;
      }
      if (p->state == PROC_ZOMBIE) {
        continue;
      }
      p->joiner = scheduler.current;
      scheduler.current->state = THREAD_WAITING;
      thread_block();
    }
  }
}

int64_t Process::run(Process* p) {
  if (p == nullptr) {
    return -1;
  }
  uint32_t pid = p->id;
  if (!p->start()) {
    return -1;
  }
  return join(pid);
}

KResult<int64_t> Process::fork(TrapFrame* tf) {
  Process* parent = current;
  if (parent == nullptr || parent->state != PROC_LIVE || tf == nullptr ||
      parent->thread == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }

  uint64_t nproc_soft = parent->rlimits[DAVEOS_RLIMIT_NPROC].soft;
  if (nproc_soft != DAVEOS_RLIM_INFINITY &&
      proc_live_count() >= static_cast<size_t>(nproc_soft)) {
    return kerr_t<int64_t>(KError::Nomem);
  }

  uint32_t id = proc_alloc_id();
  if (id == 0) {
    return kerr_t<int64_t>(KError::Nomem);
  }

  auto owned = std::unique_ptr<Process>(new (std::nothrow) Process{});
  if (!owned) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  Process* child = owned.get();
  child->id = id;
  child->state = PROC_LIVE;
  child->parent = parent;
  child->entry = parent->entry;
  child->stack_top = parent->stack_top;
  child->brk_start = parent->brk_start;
  child->brk_cur = parent->brk_cur;
  child->mmap_next = parent->mmap_next;
  memcpy(child->name, parent->name, sizeof(child->name));
  memcpy(child->sig_handler, parent->sig_handler, sizeof(child->sig_handler));
  memcpy(child->sig_sa_mask, parent->sig_sa_mask, sizeof(child->sig_sa_mask));
  memcpy(child->sig_sa_flags, parent->sig_sa_flags, sizeof(child->sig_sa_flags));
  child->sig_pending = 0;
  child->sig_mask = parent->sig_mask;
  memcpy(child->rlimits, parent->rlimits, sizeof(child->rlimits));

  if (!child->as.clone_from(parent->as)) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  if (!child->fds.clone_from(parent->fds)) {
    child->as.destroy();
    return kerr_t<int64_t>(KError::Nomem);
  }
  proc_table_insert(std::move(owned));
  children_insert(parent, child);

  void* kstack = malloc(THREAD_KSTACK_SIZE);
  if (kstack == nullptr) {
    children_remove(parent, child);
    child->fds.clear();
    child->as.destroy();
    proc_table_remove(child);
    return kerr_t<int64_t>(KError::Nomem);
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
    child->fds.clear();
    child->as.destroy();
    proc_table_remove(child);
    return kerr_t<int64_t>(KError::Nomem);
  }

  t->name = "user";
  t->priority = static_cast<uint8_t>(PROC_USER_PRIO);
  t->base_priority = static_cast<uint8_t>(PROC_USER_PRIO);
  t->proc = child;
  t->user_sp = cpu_get_sp_el0();
  t->kstack = kstack;
  t->kstack_size = THREAD_KSTACK_SIZE;
  t->waiting_mutex = nullptr;
  t->mutex_wait_next = nullptr;
  t->sp = cf;
  child->thread = t;
  scheduler.make_ready(t);

  return static_cast<int64_t>(child->id);
}

KStatus Process::exec(const char* path, uintptr_t argv_uaddr,
                      uintptr_t envp_uaddr, TrapFrame* tf) {
  if (state != PROC_LIVE || thread == nullptr || tf == nullptr ||
      path == nullptr || path[0] == '\0') {
    return kerr(KError::Inval);
  }

  std::vector<std::string> argv;
  std::vector<std::string> envp;
  if (auto st = copy_user_strvec(argv_uaddr, k_exec_max_args, &argv); !st) {
    return st;
  }
  if (auto st = copy_user_strvec(envp_uaddr, k_exec_max_env, &envp); !st) {
    return st;
  }

  auto vn = vfs.lookup(path, fds.cwd(), true);
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }

  std::unique_ptr<uint8_t[]> owned;
  std::span<const uint8_t> image;
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    DaveWireStatus st{};
    if (auto s = vn->fs()->inode_status(vn->fs_id(), &st); !s) {
      return s;
    }
    size_t sz = static_cast<size_t>(st.size);
    if (sz == 0 || sz > VFS_REG_MAX) {
      return kerr(KError::Inval);
    }
    owned.reset(new (std::nothrow) uint8_t[sz]);
    if (!owned) {
      return kerr(KError::Nomem);
    }
    auto n = vn->fs()->read_kernel(vn->fs_id(), 0, owned.get(), sz);
    if (!n || *n != sz) {
      return kerr(KError::Inval);
    }
    image = {owned.get(), sz};
  } else {
    if (vn->data() == nullptr || vn->size() == 0) {
      return kerr(KError::Inval);
    }
    image = vn->bytes();
  }

  size_t stack_pages = exec_stack_pages(argv, envp);
  if (stack_pages < USER_STACK_INIT_PAGES) {
    stack_pages = USER_STACK_INIT_PAGES;
  }

  AddrSpace neu;
  if (!neu.create()) {
    return kerr(KError::Nomem);
  }

  ElfLoader elf(image);
  if (!elf.valid() || !elf.load_into(neu)) {
    neu.destroy();
    return kerr(KError::Inval);
  }
  if (!map_user_stack(neu, stack_pages) || !map_user_sigtramp(neu)) {
    neu.destroy();
    return kerr(KError::Nomem);
  }

  uintptr_t new_entry = elf.entry();
  as.take_from(neu);
  entry = new_entry;
  brk_start = USER_HEAP_BASE;
  brk_cur = USER_HEAP_BASE;
  mmap_next = USER_MMAP_BASE;
  set_proc_name(this, path);
  memset(sig_handler, 0, sizeof(sig_handler));
  memset(sig_sa_mask, 0, sizeof(sig_sa_mask));
  memset(sig_sa_flags, 0, sizeof(sig_sa_flags));
  sig_pending = 0;
  sig_mask = 0;

  as.activate();
  auto sp = write_exec_stack(argv, envp);
  if (!sp) {
    return kerr(KError::Fault);
  }
  stack_top = *sp;

  memset(tf, 0, sizeof(*tf));
  tf->elr = new_entry;
  tf->spsr = 0; /* EL0t */

  thread->user_sp = stack_top;
  thread->sp = tf;
  cpu_set_sp_el0(stack_top);
  return kok();
}

KResult<int> Process::getprocs(uintptr_t buf_uaddr, int max) {
  if (buf_uaddr == 0 || max <= 0) {
    return kerr_t<int>(KError::Inval);
  }
  if (static_cast<size_t>(max) > PROC_MAX) {
    max = static_cast<int>(PROC_MAX);
  }
  DaveOsProcInfo local[PROC_MAX]{};
  int n = 0;
  {
    IrqSave lock;
    contract_assert(proc_table != nullptr);
    for (size_t i = 0; i < proc_table->size() && n < max; i++) {
      Process* p = (*proc_table)[i].get();
      if (p == nullptr) {
        continue;
      }
      local[n].pid = p->id;
      local[n].ppid = p->parent != nullptr ? p->parent->id : 0;
      local[n].state = static_cast<uint32_t>(p->state);
      memcpy(local[n].name, p->name, sizeof(local[n].name));
      n++;
    }
  }
  if (n > 0 &&
      !UAccess::copyout(buf_uaddr, local, static_cast<size_t>(n) * sizeof(local[0]))) {
    return kerr_t<int>(KError::Fault);
  }
  return n;
}

KStatus Process::wait(uint32_t pid, int* status_out, int require_child) {
  Process* p = proc_find(pid);
  if (p == nullptr || p->state != PROC_ZOMBIE) {
    return kerr(KError::NotFound);
  }
  if (require_child && (current == nullptr || p->parent != current)) {
    return kerr(KError::Inval);
  }
  proc_reap(p, status_out);
  return kok();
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

  for (size_t i = 0; i < proc_table->size(); i++) {
    Process* p = (*proc_table)[i].get();
    if (p != nullptr && p->state == PROC_ZOMBIE) {
      uint32_t pid = p->id;
      proc_reap(p, status_out);
      return pid;
    }
  }
  return 0;
}

KResult<int64_t> Process::waitpid_el0(uint32_t pid, uintptr_t status_uaddr) {
  Process* self = current;
  if (self == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }

  if (pid == 0) {
    int status = 0;
    uint32_t got = wait_any(&status, 1);
    if (got != 0) {
      if (status_uaddr != 0 &&
          !UAccess::copyout(status_uaddr, &status, sizeof(status))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return static_cast<int64_t>(got);
    }
    if (!has_live_child(self)) {
      return kerr_t<int64_t>(KError::NotFound);
    }
  } else {
    Process* child = proc_find(pid);
    if (child == nullptr || child->parent != self) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    if (child->state == PROC_ZOMBIE) {
      int status = 0;
      proc_reap(child, &status);
      if (status_uaddr != 0 &&
          !UAccess::copyout(status_uaddr, &status, sizeof(status))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return static_cast<int64_t>(pid);
    }
  }

  {
    IrqSave lock;
    self->wait_pid = pid;
    self->wait_status_uaddr = status_uaddr;
    self->wait_thread = scheduler.current;
    scheduler.current->state = THREAD_WAITING;
  }
  return kerr_t<int64_t>(KError::IoBlock);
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
  p->fds.clear();
  p->as.destroy();
  proc_table_remove(p);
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

/* Deschedule a non-current process (READY/SLEEPING → WAITING). */
void stop_other(Process* p) {
  Thread* t = p->thread;
  p->state = PROC_STOPPED;
  if (t != nullptr && t != scheduler.current) {
    scheduler.park(t);
  }
  if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
    (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
  }
}

void cont_other(Process* p) {
  if (p->state != PROC_STOPPED) {
    return;
  }
  p->state = PROC_LIVE;
  p->sig_pending &= ~daveos_sig_bit(DAVEOS_SIGSTOP);
  Thread* t = p->thread;
  if (t != nullptr && t->state == THREAD_WAITING && t != scheduler.current) {
    scheduler.wake(t);
  }
}

/* Wake a sleeping peer so pending signals can be delivered. */
void wake_for_signal(Process* p) {
  Thread* t = p->thread;
  if (t == nullptr || t == scheduler.current) {
    return;
  }
  if (t->state == THREAD_SLEEPING) {
    scheduler.park(t);
    scheduler.wake(t);
  }
}

bool signal_blocked(const Process* p, int sig) {
  if (daveos_sig_uncatchable(sig)) {
    return false;
  }
  return (p->sig_mask & daveos_sig_bit(sig)) != 0;
}

}  // namespace

KStatus Process::kill(uint32_t pid, int sig) {
  if (!daveos_sig_valid(sig)) {
    return kerr(KError::Inval);
  }
  Process* p = proc_find(pid);
  if (p == nullptr) {
    return kerr(KError::NotFound);
  }

  /* SIGCONT may target a stopped process; everything else needs LIVE/STOPPED. */
  if (sig == DAVEOS_SIGCONT) {
    if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
      return kerr(KError::NotFound);
    }
  } else if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
    return kerr(KError::NotFound);
  }

  if (sig == DAVEOS_SIGCONT) {
    cont_other(p);
    /* Fall through: may also run a CONT handler if installed. */
  }

  if (sig == DAVEOS_SIGSTOP) {
    p->sig_pending |= daveos_sig_bit(sig);
    if (p != current) {
      stop_other(p);
    }
    return kok();
  }

  uint64_t handler = p->sig_handler[sig];
  if (sig != DAVEOS_SIGKILL &&
      (handler == DAVEOS_SIG_IGN ||
       (handler == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig)))) {
    return kok();
  }

  /* Default SIGCONT with no handler: continue only (already done). */
  if (sig == DAVEOS_SIGCONT && handler == DAVEOS_SIG_DFL) {
    return kok();
  }

  p->sig_pending |= daveos_sig_bit(sig);

  if (!signal_blocked(p, sig)) {
    wake_for_signal(p);
  }

  bool force_fatal =
      sig == DAVEOS_SIGKILL ||
      (handler == DAVEOS_SIG_DFL && !daveos_sig_default_ignore(sig) &&
       sig != DAVEOS_SIGCONT && sig != DAVEOS_SIGSTOP);

  if (!force_fatal) {
    return kok();
  }

  if (p == current) {
    return kok();
  }

  if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
    (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
  }
  proc_orphan_children(p);
  terminate_other(p, sig);
  return kok();
}

SigDeliver Process::deliver_signals(TrapFrame* tf, bool restartable) {
  Process* p = current;
  if (p == nullptr || tf == nullptr || scheduler.current == nullptr) {
    return SigDeliver::None;
  }
  if (p->state != PROC_LIVE && p->state != PROC_STOPPED) {
    return SigDeliver::None;
  }
  if (p->sig_pending == 0) {
    return SigDeliver::None;
  }

  uint32_t pending = p->sig_pending;
  int chosen = 0;
  uint64_t handler = DAVEOS_SIG_DFL;

  if ((pending & daveos_sig_bit(DAVEOS_SIGKILL)) != 0) {
    chosen = DAVEOS_SIGKILL;
    handler = DAVEOS_SIG_DFL;
  } else if ((pending & daveos_sig_bit(DAVEOS_SIGSTOP)) != 0) {
    chosen = DAVEOS_SIGSTOP;
    handler = DAVEOS_SIG_DFL;
  } else {
    int sig = 1;
    while (sig < DAVEOS_NSIG) {
      uint32_t bit = daveos_sig_bit(sig);
      if ((pending & bit) != 0) {
        if (signal_blocked(p, sig)) {
          sig++;
          continue;
        }
        uint64_t h = p->sig_handler[sig];
        if (h == DAVEOS_SIG_IGN ||
            (h == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig)) ||
            (h == DAVEOS_SIG_DFL && sig == DAVEOS_SIGCONT)) {
          p->sig_pending &= ~bit;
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
    return SigDeliver::None;
  }

  p->sig_pending &= ~daveos_sig_bit(chosen);

  if (chosen == DAVEOS_SIGSTOP) {
    p->state = PROC_STOPPED;
    if (p->parent != nullptr && p->parent->state == PROC_LIVE) {
      (void)Process::kill(p->parent->id, DAVEOS_SIGCHLD);
    }
    scheduler.current->state = THREAD_WAITING;
    return SigDeliver::Stopped;
  }

  if (chosen == DAVEOS_SIGKILL ||
      (handler == DAVEOS_SIG_DFL && chosen != DAVEOS_SIGCONT) ||
      handler == DAVEOS_SIG_IGN) {
    p->exit_with(PROC_EXIT_SIGNAL(chosen));
    return SigDeliver::Exited;
  }

  /* Caught handler (or catchable CONT). */
  uintptr_t usp = cpu_get_sp_el0();
  usp &= ~static_cast<uintptr_t>(0xfu);
  if (usp < sizeof(SigFrame)) {
    p->exit_with(PROC_EXIT_SIGNAL(chosen));
    return SigDeliver::Exited;
  }
  uintptr_t frame_usp = usp - sizeof(SigFrame);

  uint32_t sa_flags = p->sig_sa_flags[chosen];
  SigFrame frame{};
  frame.old_mask = p->sig_mask;
  frame.sa_flags = sa_flags;
  for (int i = 0; i < 31; i++) {
    frame.x[i] = tf->x[i];
  }
  frame.elr = tf->elr;
  if (restartable && (sa_flags & DAVEOS_SA_RESTART) != 0 && frame.elr >= 4) {
    frame.elr -= 4; /* re-execute the svc after sigreturn */
  }
  frame.spsr = tf->spsr;
  frame.usp = usp;
  frame.sig = chosen;
  frame.magic = SIGFRAME_MAGIC;

  if (!UAccess::copyout(frame_usp, &frame, sizeof(frame))) {
    p->exit_with(PROC_EXIT_SIGNAL(chosen));
    return SigDeliver::Exited;
  }

  uint32_t new_mask = p->sig_mask | p->sig_sa_mask[chosen];
  if ((sa_flags & DAVEOS_SA_NODEFER) == 0) {
    new_mask |= daveos_sig_bit(chosen);
  }
  p->sig_mask = daveos_sig_mask_sanitize(new_mask);

  cpu_set_sp_el0(frame_usp);
  scheduler.current->user_sp = frame_usp;

  memset(tf->x, 0, sizeof(tf->x));
  tf->x[0] = static_cast<uint64_t>(chosen);
  tf->x[30] = USER_SIGTRAMP_BASE;
  tf->elr = handler;
  tf->spsr = 0; /* EL0t */
  return SigDeliver::Handled;
}

KStatus Process::sigaction(int sig, uintptr_t act_uaddr, uintptr_t old_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || !daveos_sig_valid(sig) ||
      daveos_sig_uncatchable(sig)) {
    return kerr(KError::Inval);
  }

  if (old_uaddr != 0) {
    DaveSigaction old{};
    old.sa_handler = p->sig_handler[sig];
    old.sa_mask = p->sig_sa_mask[sig];
    old.sa_flags = p->sig_sa_flags[sig];
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }

  if (act_uaddr != 0) {
    DaveSigaction act{};
    if (!UAccess::copyin(&act, act_uaddr, sizeof(act))) {
      return kerr(KError::Fault);
    }
    p->sig_handler[sig] = act.sa_handler;
    p->sig_sa_mask[sig] = daveos_sig_mask_sanitize(act.sa_mask);
    p->sig_sa_flags[sig] = act.sa_flags;
  }
  return kok();
}

KStatus Process::sigreturn(TrapFrame* tf) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || tf == nullptr ||
      scheduler.current == nullptr) {
    return kerr(KError::Inval);
  }

  uintptr_t frame_usp = cpu_get_sp_el0();
  SigFrame frame{};
  if (!UAccess::copyin(&frame, frame_usp, sizeof(frame))) {
    return kerr(KError::Fault);
  }
  if (frame.magic != SIGFRAME_MAGIC) {
    return kerr(KError::Inval);
  }

  for (int i = 0; i < 31; i++) {
    tf->x[i] = frame.x[i];
  }
  tf->elr = frame.elr;
  tf->spsr = frame.spsr;
  cpu_set_sp_el0(frame.usp);
  scheduler.current->user_sp = frame.usp;
  p->sig_mask = daveos_sig_mask_sanitize(frame.old_mask);
  return kok();
}

KStatus Process::sigprocmask(int how, uintptr_t set_uaddr,
                             uintptr_t old_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }

  uint32_t old = p->sig_mask;
  if (old_uaddr != 0) {
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }

  if (set_uaddr == 0) {
    return kok();
  }

  uint32_t set = 0;
  if (!UAccess::copyin(&set, set_uaddr, sizeof(set))) {
    return kerr(KError::Fault);
  }
  set = daveos_sig_mask_sanitize(set);

  switch (how) {
    case DAVEOS_SIG_BLOCK:
      p->sig_mask = daveos_sig_mask_sanitize(p->sig_mask | set);
      break;
    case DAVEOS_SIG_UNBLOCK:
      p->sig_mask &= ~set;
      break;
    case DAVEOS_SIG_SETMASK:
      p->sig_mask = set;
      break;
    default:
      return kerr(KError::Inval);
  }
  return kok();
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

KResult<int64_t> Process::brk(uintptr_t new_brk) {
  if (state != PROC_LIVE) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (new_brk == 0) {
    return static_cast<int64_t>(brk_cur);
  }
  if (new_brk < brk_start || new_brk > USER_HEAP_MAX) {
    return kerr_t<int64_t>(KError::Inval);
  }

  uintptr_t old_page = page_align_up(brk_cur);
  uintptr_t new_page = page_align_up(new_brk);

  if (new_page > old_page) {
    if (!as.map_anon(old_page, new_page - old_page, VMM_PAGE_RW_EL0)) {
      return kerr_t<int64_t>(KError::Nomem);
    }
  } else if (new_page < old_page) {
    as.unmap_range(new_page, old_page - new_page);
  }

  brk_cur = new_brk;
  return static_cast<int64_t>(brk_cur);
}

KResult<int64_t> Process::mmap(uintptr_t addr, size_t len, int prot, int flags,
                               int fd, int64_t offset) {
  if (state != PROC_LIVE || len == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }

  const bool anon = (flags & DAVEOS_MAP_ANONYMOUS) != 0;
  const bool shared = (flags & DAVEOS_MAP_SHARED) != 0;
  const bool priv = (flags & DAVEOS_MAP_PRIVATE) != 0;
  if (!anon) {
    if (shared == priv) {
      return kerr_t<int64_t>(KError::Inval); /* need exactly one of SHARED/PRIVATE */
    }
    if (fd < 0 || offset < 0 ||
        (static_cast<uint64_t>(offset) & (PAGE_SIZE - 1u)) != 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
  }

  size_t map_len = page_align_up(len);
  unsigned vflags = prot_to_flags(prot);
  if (vflags == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }

  Vnode* file_vn = nullptr;
  if (!anon) {
    File* f = fds.file(fd);
    if (f == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    file_vn = f->vnode();
    if (file_vn == nullptr || file_vn->kind() != VnodeKind::Reg) {
      return kerr_t<int64_t>(KError::Inval);
    }
  }

  uintptr_t va;
  if ((flags & DAVEOS_MAP_FIXED) != 0) {
    if (addr == 0 || (addr & (PAGE_SIZE - 1u)) != 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    va = addr;
    if (va < USER_MMAP_BASE || va + map_len > USER_MMAP_END ||
        va + map_len < va) {
      return kerr_t<int64_t>(KError::Inval);
    }
    as.unmap_range(va, map_len);
  } else {
    va = page_align_up(mmap_next);
    if (va < USER_MMAP_BASE) {
      va = USER_MMAP_BASE;
    }
    if (va + map_len > USER_MMAP_END || va + map_len < va) {
      return kerr_t<int64_t>(KError::Nomem);
    }
  }

  if (anon) {
    if (!as.map_anon(va, map_len, vflags)) {
      return kerr_t<int64_t>(KError::Nomem);
    }
  } else if (shared) {
    /* MAP_SHARED: tmpfs/ramfs vnode pages only (davefs not yet). */
    if (file_vn->fs() != nullptr && file_vn->fs_id() != 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    size_t file_base = static_cast<size_t>(offset);
    size_t need = file_base + map_len;
    if (auto st = file_vn->ensure_shm_pages(need); !st) {
      return kerr_t<int64_t>(st.error());
    }
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
      size_t page_i = (file_base + off) / PAGE_SIZE;
      void* kpage = file_vn->shm_page(page_i);
      if (kpage == nullptr) {
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Nomem);
      }
      pmm.ref(kpage);
      uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
      if (auto st = as.map_page(va + off, pa, vflags, VMM_SOFT_SHARED); !st) {
        pmm.unref(kpage);
        as.unmap_range(va, off);
        return kerr_t<int64_t>(st.error());
      }
    }
  } else {
    /* MAP_PRIVATE: eager private copy. */
    size_t file_base = static_cast<size_t>(offset);
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
      auto page = pmm.alloc();
      if (!page) {
        as.unmap_range(va, off);
        return kerr_t<int64_t>(KError::Nomem);
      }
      void* kpage = *page;
      size_t file_off = file_base + off;
      if (file_vn->fs() != nullptr && file_vn->fs_id() != 0) {
        auto n = file_vn->fs()->read_kernel(file_vn->fs_id(), file_off, kpage,
                                            PAGE_SIZE);
        if (!n) {
          pmm.free(kpage);
          as.unmap_range(va, off);
          return kerr_t<int64_t>(n.error());
        }
      } else if (file_vn->has_shm_pages()) {
        size_t page_i = file_off / PAGE_SIZE;
        size_t page_off = file_off % PAGE_SIZE;
        void* src = file_vn->shm_page(page_i);
        size_t copy = 0;
        if (src != nullptr && file_off < file_vn->size()) {
          copy = file_vn->size() - file_off;
          if (copy > PAGE_SIZE - page_off) {
            copy = PAGE_SIZE - page_off;
          }
          if (copy > PAGE_SIZE) {
            copy = PAGE_SIZE;
          }
          memcpy(kpage, static_cast<uint8_t*>(src) + page_off, copy);
        }
        if (copy < PAGE_SIZE) {
          memset(static_cast<uint8_t*>(kpage) + copy, 0, PAGE_SIZE - copy);
        }
      } else {
        auto bytes = file_vn->bytes();
        size_t copy = 0;
        if (file_off < bytes.size()) {
          copy = bytes.size() - file_off;
          if (copy > PAGE_SIZE) {
            copy = PAGE_SIZE;
          }
          if (copy > 0) {
            memcpy(kpage, bytes.data() + file_off, copy);
          }
        }
        if (copy < PAGE_SIZE) {
          memset(static_cast<uint8_t*>(kpage) + copy, 0, PAGE_SIZE - copy);
        }
      }
      uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
      if (auto st = as.map_page(va + off, pa, vflags); !st) {
        pmm.free(kpage);
        as.unmap_range(va, off);
        return kerr_t<int64_t>(st.error());
      }
    }
  }

  if ((flags & DAVEOS_MAP_FIXED) == 0) {
    mmap_next = va + map_len;
  }
  return static_cast<int64_t>(va);
}

KStatus Process::munmap(uintptr_t addr, size_t len) {
  if (state != PROC_LIVE || len == 0) {
    return kerr(KError::Inval);
  }
  if ((addr & (PAGE_SIZE - 1u)) != 0) {
    return kerr(KError::Inval);
  }
  size_t map_len = page_align_up(len);
  if (addr + map_len < addr) {
    return kerr(KError::Inval);
  }
  as.unmap_range(addr, map_len);
  return kok();
}

KStatus Process::prlimit64(uint32_t pid, int resource, uintptr_t new_uaddr,
                           uintptr_t old_uaddr) {
  Process* self = current;
  if (self == nullptr || self->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (resource < 0 || resource >= DAVEOS_RLIMIT_NLIMITS) {
    return kerr(KError::Inval);
  }
  Process* target = self;
  if (pid != 0 && pid != self->id) {
    /* No cross-process rlimit changes yet (would need ptrace-like creds). */
    return kerr(KError::Inval);
  }

  DaveOsRlimit old = target->rlimits[resource];
  if (old_uaddr != 0) {
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }

  if (new_uaddr == 0) {
    return kok();
  }

  DaveOsRlimit neu{};
  if (!UAccess::copyin(&neu, new_uaddr, sizeof(neu))) {
    return kerr(KError::Fault);
  }
  if (neu.soft > neu.hard) {
    return kerr(KError::Inval);
  }
  uint64_t ceiling = rlimit_ceiling(resource);
  if (neu.hard > ceiling) {
    return kerr(KError::Inval);
  }
  if (resource == DAVEOS_RLIMIT_NOFILE && neu.soft == 0) {
    return kerr(KError::Inval);
  }
  /* Soft may sit below currently open fds / live procs; new allocs fail. */
  target->rlimits[resource] = neu;
  if (resource == DAVEOS_RLIMIT_NOFILE) {
    target->fds.set_nofile(static_cast<size_t>(neu.soft));
  }
  return kok();
}
