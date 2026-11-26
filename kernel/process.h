#pragma once

#include "daveos_syscalls.h"
#include "fdtable.h"
#include "signal.h"
#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

#include "thread.h"

/* Exit status when EL0 dies on a page / permission fault. */
#define PROC_EXIT_FAULT (-11)

/*
 * Legacy waitpid block marker. Prefer KError::IoBlock / kis_block().
 * Distinct from VFS_IO_BLOCK historically; both mean sched_block_switch.
 */
#define PROC_WAIT_BLOCK (-2)

#define PROC_USER_PRIO 15u

/* Bounded process table (inplace_vector); pid N lives at slot N-1. */
inline constexpr size_t PROC_MAX = 16;

enum ProcState {
  PROC_LIVE = 0,
  PROC_ZOMBIE = 1,
  PROC_STOPPED = 2, /* SIGSTOP — thread descheduled until SIGCONT */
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
  static Process* create_elf(const void* elf_image, size_t elf_len)
      pre(elf_image != nullptr)
      pre(elf_len > 0);

  /* Attach a kernel thread and make this process runnable. */
  [[nodiscard]] KStatus start();

  /* Block until pid is a zombie, reap it, return exit status (or -1). */
  static int64_t join(uint32_t pid);

  /* Create + start + join. */
  static int64_t run(Process* p) pre(p != nullptr);

  /*
   * Duplicate the current process; child is made runnable with x0=0 at the
   * instruction after the fork svc. Returns child pid to the parent.
   */
  [[nodiscard]] static KResult<int64_t> fork(TrapFrame* tf)
      pre(tf != nullptr);

  /*
   * Replace this process's address space with an ELF loaded from VFS path
   * |path|. |argv_uaddr|/|envp_uaddr| are user pointers to NULL-terminated
   * char* arrays (either may be 0 for empty). On success rewrites |tf| /
   * SP_EL0 for the new image (argc/argv/envp on the user stack).
   */
  [[nodiscard]] KStatus exec(const char* path, uintptr_t argv_uaddr,
                             uintptr_t envp_uaddr, TrapFrame* tf)
      pre(path != nullptr)
      pre(tf != nullptr);

  /*
   * Reap a zombie. require_child: must be a child of Process::current.
   */
  [[nodiscard]] static KStatus wait(uint32_t pid, int* status_out,
                                    int require_child);

  static uint32_t wait_any(int* status_out, int require_child);

  /*
   * EL0 waitpid. Returns child pid, KError on failure, or KError::IoBlock if
   * the caller must sched_block_switch (waker fills tf->x[0]).
   */
  [[nodiscard]] static KResult<int64_t> waitpid_el0(uint32_t pid,
                                                 uintptr_t status_uaddr);

  static void destroy(Process* p) pre(p != nullptr);

  /* Mark zombie, free user pages, wake join/wait; caller then block-switches. */
  void exit_with(int status);

  /*
   * Queue |sig| for |pid|. Fatal defaults terminate the target (self:
   * deferred to deliver_signals on syscall return). Caught signals stay
   * pending until delivery builds a user SigFrame.
   */
  [[nodiscard]] static KStatus kill(uint32_t pid, int sig);

  /*
   * Deliver one pending unmasked signal for the current process into |tf|.
   * If |restartable|, a caught handler with SA_RESTART rewinds ELR to the svc.
   */
  [[nodiscard]] static SigDeliver deliver_signals(TrapFrame* tf,
                                                  bool restartable = false)
      pre(tf != nullptr);

  /* Install/query handler. Cannot change SIGKILL / SIGSTOP. */
  [[nodiscard]] static KStatus sigaction(int sig, uintptr_t act_uaddr,
                                         uintptr_t old_uaddr);

  /* Restore registers and signal mask from the SigFrame at SP_EL0. */
  [[nodiscard]] static KStatus sigreturn(TrapFrame* tf) pre(tf != nullptr);

  /* Block/unblock/set the process signal mask (KILL/STOP bits ignored). */
  [[nodiscard]] static KStatus sigprocmask(int how, uintptr_t set_uaddr,
                                           uintptr_t old_uaddr);

  /*
   * Copy up to |max| process-table rows into a user DaveOsProcInfo[].
   * Returns the number of entries written.
   */
  [[nodiscard]] static KResult<int> getprocs(uintptr_t buf_uaddr, int max);

  /* Set/query the program break. |new_brk|==0 queries. */
  [[nodiscard]] KResult<int64_t> brk(uintptr_t new_brk);

  /* mmap: anonymous, MAP_PRIVATE file (eager fill), or MAP_SHARED tmpfs. */
  [[nodiscard]] KResult<int64_t> mmap(uintptr_t addr, size_t len, int prot,
                                      int flags, int fd, int64_t offset);

  /* Unmap a range previously returned by mmap/brk growth. */
  [[nodiscard]] KStatus munmap(uintptr_t addr, size_t len);

  /*
   * Linux-like prlimit64(2) for |pid| (0 = current). Only the calling
   * process may change its own limits; other pids are rejected.
   */
  [[nodiscard]] static KStatus prlimit64(uint32_t pid, int resource,
                                         uintptr_t new_uaddr,
                                         uintptr_t old_uaddr);

  /*
   * Non-trivial (embeds FdTable). Owned exclusively by the bounded process
   * table (inplace_vector of unique_ptr, PROC_MAX); parent/children/current
   * are non-owning observers.
   */
  Process() = default;
  ~Process() = default;

  void init_rlimits();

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
  char name[16]{}; /* short label for ps (exec basename / "user") */
  AddrSpace as;
  FdTable fds;
  uint32_t sig_pending = 0; /* bit N set => signal N pending */
  uint32_t sig_mask = 0;    /* bit N set => signal N blocked */
  /* sa_handler per signal: 0=DFL, 1=IGN, else user PC. [0] unused. */
  uint64_t sig_handler[DAVEOS_NSIG]{};
  uint32_t sig_sa_mask[DAVEOS_NSIG]{};
  uint32_t sig_sa_flags[DAVEOS_NSIG]{};
  uintptr_t entry = 0;
  uintptr_t stack_top = 0;
  uintptr_t brk_start = 0;
  uintptr_t brk_cur = 0; /* current program break (field; method is brk()) */
  uintptr_t mmap_next = 0;
  DaveOsRlimit rlimits[DAVEOS_RLIMIT_NLIMITS]{};
};

