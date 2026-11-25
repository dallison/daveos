#ifndef DAVEOS_PROCESS_H_
#define DAVEOS_PROCESS_H_

#include "signal.h"
#include "vfs.h"
#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

#include "thread.h"

/* Exit status when EL0 dies on a page / permission fault. */
#define PROC_EXIT_FAULT (-11)

/* waitpid should block; syscall path must sched_block_switch. */
#define PROC_WAIT_BLOCK (-2)

#define PROC_USER_PRIO 15u

enum ProcState {
  PROC_LIVE = 0,
  PROC_ZOMBIE = 1,
};

class Process {
 public:
  /* The process whose address space is currently active on TTBR0. */
  static Process* current;

  static void init();

  /*
   * Allocate a process, load an AArch64 ELF64 image into a fresh address
   * space, and map a kernel-provided user stack. Does not enter EL0.
   */
  static Process* create_elf(const void* elf_image, size_t elf_len);

  /* Attach a kernel thread and make this process runnable. */
  int start();

  /* Block until pid is a zombie, reap it, return exit status (or -1). */
  static long join(uint32_t pid);

  /* Create + start + join. */
  static long run(Process* p);

  /*
   * Duplicate the current process; child is made runnable with x0=0 at the
   * instruction after the fork svc. Returns child pid to the parent.
   */
  static long fork(TrapFrame* tf);

  /*
   * Replace this process's address space with an embedded ELF looked up by
   * |name|. On success rewrites |tf| to enter the new image at e_entry
   * (does not return to the old program). Returns 0 or -1.
   */
  long exec(const char* name, TrapFrame* tf);

  /*
   * Reap a zombie. require_child: must be a child of Process::current.
   * Returns 0 or -1.
   */
  static int wait(uint32_t pid, int* status_out, int require_child);

  static uint32_t wait_any(int* status_out, int require_child);

  /*
   * EL0 waitpid. Returns child pid, -1 on error, or PROC_WAIT_BLOCK if the
   * caller must sched_block_switch (waker fills tf->x[0]).
   */
  static long waitpid_el0(uint32_t pid, uintptr_t status_uaddr);

  static void destroy(Process* p);

  /* Mark zombie, free user pages, wake join/wait; caller then block-switches. */
  void exit_with(int status);

  /*
   * Queue |sig| for |pid|. Fatal defaults terminate the target (self:
   * deferred to deliver_signals on syscall return). Caught signals stay
   * pending until delivery builds a user SigFrame. Returns 0 or -1.
   */
  static long kill(uint32_t pid, int sig);

  /*
   * Deliver one pending signal for the current process into |tf|.
   * Returns 0 (none), 1 (exited — block_switch), or 2 (handler armed —
   * return to EL0 without overwriting x0).
   */
  static int deliver_signals(TrapFrame* tf);

  /* Install/query handler. Cannot change SIGKILL. */
  static long sigaction(int sig, uintptr_t act_uaddr, uintptr_t old_uaddr);

  /* Restore registers from the SigFrame at SP_EL0. */
  static long sigreturn(TrapFrame* tf);

  /* Set/query the program break. |new_brk|==0 queries. Returns break or -1. */
  long brk(uintptr_t new_brk);

  /* Anonymous mmap. Returns mapped VA or -1. */
  long mmap(uintptr_t addr, size_t len, int prot, int flags);

  /* Unmap a range previously returned by mmap/brk growth. Returns 0 or -1. */
  long munmap(uintptr_t addr, size_t len);

  /* Non-trivial (embeds FdTable's std::vector). Use new / delete. */
  Process() = default;
  ~Process() = default;

  Process* parent = nullptr;
  Process* children = nullptr; /* singly-linked via sibling */
  Process* sibling = nullptr;
  Thread* thread = nullptr;
  Thread* joiner = nullptr;      /* kernel thread blocked in Process::join */
  Thread* wait_thread = nullptr; /* parent blocked in waitpid */
  uint32_t wait_pid = 0;         /* 0 = any child */
  uintptr_t wait_status_uaddr = 0;
  uint32_t id = 0;
  ProcState state = PROC_LIVE;
  int exit_status = 0;
  AddrSpace as;
  FdTable fds;
  uint32_t sig_pending = 0; /* bit N set => signal N pending */
  /* sa_handler per signal: 0=DFL, 1=IGN, else user PC. [0] unused. */
  uint64_t sig_handler[DAVEOS_NSIG]{};
  uintptr_t entry = 0;
  uintptr_t stack_top = 0;
  uintptr_t brk_start = 0;
  uintptr_t brk_cur = 0; /* current program break (field; method is brk()) */
  uintptr_t mmap_next = 0;
};

#endif /* DAVEOS_PROCESS_H_ */
