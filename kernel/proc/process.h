#pragma once

#include "daveos_syscalls.h"
#include "exec_profile.h"
#include "fdtable.h"
#include "signal.h"
#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "ns.h"
#include "thread.h"
#include "safety.h"

struct DynObject;
struct SharedFileMap;
struct PrivateFileMap;
class Cgroup;
class Vnode;

/*
 * Legacy waitpid block marker. Prefer KError::IoBlock / kis_block().
 * Distinct from VFS_IO_BLOCK historically; both mean sched_block_switch.
 */
#define PROC_WAIT_BLOCK (-2)

/*
 * SCHED_OTHER threads share a queue priority. Their individual nice values
 * change the timeslice, not who preempts whom.
 */
#define PROC_USER_PRIO 32u
#define PROC_NICE_MIN (-20)
#define PROC_NICE_MAX 19
/* setpriority/getpriority `which` (Linux values); only PRIO_PROCESS is
 * implemented. */
#define PROC_PRIO_PROCESS 0
#define PROC_PRIO_PGRP 1
#define PROC_PRIO_USER 2

/*
 * Process table: pid N lives at slot N-1. Absolute capacity is PROC_CAP;
 * the live ceiling is Process::pid_max() (boot default PROC_MAX_DEFAULT,
 * adjustable via DAVEOS_SYS_SYSLIMIT).
 */
inline constexpr size_t PROC_CAP = DAVEOS_PID_CAP;
inline constexpr size_t PROC_MAX_DEFAULT = DAVEOS_PID_MAX_DEFAULT;
/* Legacy alias: prefer Process::pid_max() for the runtime ceiling. */
inline constexpr size_t PROC_MAX = PROC_CAP;

/* Linux capability numbering: CAP_LAST_CAP is 40 (CAP_CHECKPOINT_RESTORE). */
inline constexpr uint64_t kCapAllBits = (1ULL << 41) - 1;

enum ProcState {
  PROC_LIVE = 0,
  PROC_ZOMBIE = 1,
  PROC_STOPPED = 2, /* SIGSTOP — thread descheduled until SIGCONT */
};

class Process {
 public:
  /* The process whose address space is active on this CPU's TTBR0. */
  class ProcessCurrent {
   public:
    [[nodiscard]] Process* get() const { return this_cpu()->process; }
    operator Process*() const { return get(); }
    Process* operator->() const { return get(); }
    Process* operator=(Process* p) const {
      this_cpu()->process = p;
      return p;
    }
  };
  static ProcessCurrent current;

  static void init();

  /* Non-owning lookup by pid (null if unused / out of range). */
  [[nodiscard]] static Process* find(uint32_t pid);

  /* Intrusive refcount for KRefPtr<Process> (e.g. AIO worker). */
  void ref() { refs_.fetch_add(1, std::memory_order_relaxed); }
  void put() {
    if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

  /*
   * Pin this process against reap teardown while a kernel worker uses it
   * (AIO). pin() returns false once reap has claimed the process. When the
   * last pin drops after proc_reap ran, unpin() runs the deferred teardown,
   * which deletes the Process: do not touch it afterwards.
   */
  bool pin();
  void unpin();

  /* Calls |fn| for each process that has an address space (not a zombie). */
  static void for_each_alive(void (*fn)(Process* p, void* arg), void* arg);

  /* System-wide process ceiling (pid_max). */
  [[nodiscard]] static size_t pid_max();
  /* Upper bound for iteration over published pids, independent of pid_max. */
  [[nodiscard]] static size_t pid_slots();
  /* Processes inserted since boot (Linux /proc/stat "processes"). */
  [[nodiscard]] static uint32_t procs_created();
  /* Processes currently in the pid table, including unreaped zombies. */
  [[nodiscard]] static size_t live_count();
  /* Most recently allocated pid (0 if none yet). The next fork starts
   * after this id and wraps to 1 only once pid_max has been reached. */
  [[nodiscard]] static uint32_t last_pid();
  [[nodiscard]] static size_t pid_cap() { return PROC_CAP; }
  [[nodiscard]] static KStatus set_pid_max(size_t n);

  /*
   * Query/set DAVEOS_LIMIT_* (PID_MAX / THREADS_MAX). |new_uaddr|/|old_uaddr|
   * are optional user pointers to uint64_t.
   */
  [[nodiscard]] static KStatus syslimit(int which, uintptr_t new_uaddr,
                                        uintptr_t old_uaddr);

  /*
   * Allocate a process, load an AArch64 ELF64 image into a fresh address
   * space, and map a kernel-provided user stack. Does not enter EL0.
   */
  /*
   * |attach_console|: true ⇒ fds 0/1/2 on the UART (smoke). false ⇒ cwd only
   * so getty can open /dev/console and take the controlling TTY.
   */
  static Process* create_elf(const void* elf_image, size_t elf_len,
                             bool attach_console = true)
      pre(elf_image != nullptr)
      pre(elf_len > 0);

  /*
   * create_elf for an absolute path on the root filesystem. argc is 0.
   * The file buffer is released after the image is mapped. A PT_TLS
   * template, when the file has one, is kept for later thread creation.
   */
  static Process* create_from_path(const char* path,
                                   bool attach_console = true)
      pre(path != nullptr);

  /* Become session leader; clears controlling TTY. Returns new sid. */
  [[nodiscard]] static KResult<int64_t> setsid();

  /* First tty open without O_NOCTTY by a session leader claims ctty. */
  void maybe_acquire_ctty(uint32_t rdev, int flags);
  [[nodiscard]] uint32_t ctty_rdev() const { return ctty_rdev_; }
  [[nodiscard]] uint32_t sid() const { return sid_; }
  [[nodiscard]] uint32_t pgid() const { return pgid_; }

  /* Credentials are process-wide (shared by all threads). */
  [[nodiscard]] uint32_t uid() const { return ruid_; }
  [[nodiscard]] uint32_t euid() const { return euid_; }
  [[nodiscard]] uint32_t suid() const { return suid_; }
  [[nodiscard]] uint32_t gid() const { return rgid_; }
  [[nodiscard]] uint32_t egid() const { return egid_; }
  [[nodiscard]] uint32_t sgid() const { return sgid_; }
  [[nodiscard]] static KResult<int64_t> getgroups(uintptr_t list_uaddr,
                                                   int size);
  [[nodiscard]] static KStatus setuid(uint32_t uid);
  [[nodiscard]] static KStatus seteuid(uint32_t uid);
  [[nodiscard]] static KStatus setgid(uint32_t gid);
  [[nodiscard]] static KStatus setegid(uint32_t gid);
  /* Linux setresuid/setresgid: (uint32_t)-1 leaves that id unchanged. */
  [[nodiscard]] static KStatus setresuid(uint32_t ruid, uint32_t euid,
                                         uint32_t suid);
  [[nodiscard]] static KStatus setresgid(uint32_t rgid, uint32_t egid,
                                         uint32_t sgid);
  [[nodiscard]] static KStatus setgroups(int size, uintptr_t list_uaddr);

  /*
   * Process groups (setpgid/getpgid). |pid| 0 means the caller. Results are
   * 0 / a group id, or -errno (DAVEOS_E*).
   */
  [[nodiscard]] static int64_t setpgid(uint32_t pid, uint32_t pgid);
  [[nodiscard]] static int64_t getpgid(uint32_t pid);
  [[nodiscard]] static int64_t getsid(uint32_t pid);

  /*
   * Nice values (setpriority/getpriority). |which| must be PRIO_PROCESS and
   * |who| 0 (caller) or a live tid. The nice value is clamped to -20..19.
   * Lowering it needs CAP_SYS_NICE. getpriority returns the Linux
   * raw form, 20 - nice, so the result is always positive; errors are -errno.
   */
  [[nodiscard]] static int64_t setpriority(int which, uint32_t who, int nice);
  [[nodiscard]] static int64_t getpriority(int which, uint32_t who);

  /*
   * sched_setscheduler / sched_getscheduler. |tid| 0 is the caller. OTHER
   * requires sched_priority 0. FIFO and RR take 1..99 and require CAP_SYS_NICE.
   * The returned policy may include SCHED_RESET_ON_FORK.
   */
  [[nodiscard]] static int64_t sched_setscheduler(uint32_t tid, int policy,
                                                  int sched_priority);
  [[nodiscard]] static int64_t sched_getscheduler(uint32_t tid);
  [[nodiscard]] static int64_t sched_setattr(int32_t tid, uintptr_t attr_uaddr,
                                             uint32_t flags);
  [[nodiscard]] static int64_t sched_getattr(int32_t tid, uintptr_t attr_uaddr,
                                             uint32_t size, uint32_t flags);
  /* Writes the thread's sched_priority (an int) to |param_uaddr|. */
  [[nodiscard]] static int64_t sched_getparam(uint32_t tid,
                                              uintptr_t param_uaddr);
  [[nodiscard]] static int64_t sched_setparam(uint32_t tid,
                                              uintptr_t param_uaddr);
  [[nodiscard]] static int64_t sched_rr_get_interval(uint32_t tid,
                                                     uintptr_t ts_uaddr);
  [[nodiscard]] int nice() const { return thread ? thread->sched_nice : 0; }

  /* File-creation mask (the low 9 permission bits). Inherited by fork
   * and left unchanged by exec. */
  [[nodiscard]] uint32_t umask() const { return fds.umask(); }
  [[nodiscard]] static int64_t set_umask(uint32_t mask);

  /* Send |sig| to every live member of process group |pgid|. */
  [[nodiscard]] static KStatus kill_pgrp(uint32_t pgid, int sig,
                                         bool from_user = false);
  /* True when a live member of |pgid| does not ignore |sig|. */
  [[nodiscard]] static bool pgrp_takes_signal(uint32_t pgid, int sig);

  /* Foreground process group for the console (TIOCGPGRP / TIOCSPGRP). */
  [[nodiscard]] static uint32_t tty_fg_pgid();
  [[nodiscard]] static KStatus tty_set_fg_pgid(uint32_t pgid);

  /*
   * If the current process is in the background on its ctty, queue SIGTTIN
   * to its process group and return IoBlock so the read can be retried after
   * the job is continued in the foreground. Returns Ok when I/O may proceed.
   */
  [[nodiscard]] static KStatus tty_check_read();
  /* Background write → SIGTTOU when the ctty has TOSTOP set. */
  [[nodiscard]] static KStatus tty_check_write();

  /* Consume a console ISIG byte (VINTR / VQUIT / VSUSP). True if eaten.
   * A foreground group that ignores SIGINT is given the byte instead, so
   * the shell can cancel the line. */
  [[nodiscard]] static bool tty_input_control(char c);

  /*
   * Linux capability sets and securebits. |header_uaddr| / |data_uaddr| are
   * user pointers to a __user_cap_header and __user_cap_data[]. Results are 0
   * or -errno.
   */
  [[nodiscard]] static int64_t cap_get(uintptr_t header_uaddr,
                                       uintptr_t data_uaddr);
  [[nodiscard]] static int64_t cap_set(uintptr_t header_uaddr,
                                       uintptr_t data_uaddr);

  /* prctl(2) subset: PR_SET/GET_NAME, DUMPABLE, TIMERSLACK, SECUREBITS, CAP_AMBIENT. */
  [[nodiscard]] static int64_t prctl(int option, uint64_t arg2, uint64_t arg3,
                                     uint64_t arg4, uint64_t arg5);

  /*
   * CPU affinity. The kernel has one CPU, so a mask is valid when it names
   * CPU 0. get returns the mask size in bytes; both return -errno on failure.
   */
  [[nodiscard]] static int64_t set_affinity(uint32_t pid, size_t len,
                                            uintptr_t mask_uaddr);
  [[nodiscard]] static int64_t get_affinity(uint32_t pid, size_t len,
                                            uintptr_t mask_uaddr);

  static constexpr size_t k_ngroups_max = 64;

  /* Attach a kernel thread and make this process runnable. */
  [[nodiscard]] KStatus start();

  /* Block until pid is a zombie, reap it, return exit status (or -1). */
  static int64_t join(uint32_t pid);

  /*
   * Designate init (pid 1) as the adopter of orphaned children, as Unix does
   * when a parent exits. Null (no init) orphans are reaped on their own exit.
   */
  static void set_init_reaper(Process* p);

  /* Reap parentless zombies left by exits, from a context not on their stack. */
  static void reap_orphan_zombies();

  /* Create + start + join. */
  static int64_t run(Process& p);

  /*
   * Duplicate the current process; child is made runnable with x0=0 at the
   * instruction after the fork svc. Returns child pid to the parent.
   */
  [[nodiscard]] static KResult<int64_t> fork(TrapFrame& tf);

  /*
   * Linux-like clone(2). The low byte is the signal sent to the parent when
   * this child exits (0 sends none). |child_stack| of 0 keeps the parent's
   * SP; otherwise the child's SP_EL0 is set to it. With CLONE_PIDFD,
   * *parent_tid receives the new pidfd.
   */
  [[nodiscard]] static KResult<int64_t> clone(TrapFrame& tf, uint64_t flags,
                                              uintptr_t child_stack,
                                              uintptr_t parent_tid,
                                              uintptr_t tls,
                                              uintptr_t child_tid);

  /* Decoded clone/clone3 arguments (addresses are user pointers). */
  struct CloneArgs {
    uint64_t flags = 0;        /* CLONE_* plus the exit signal (low byte) */
    uintptr_t child_stack = 0; /* child SP_EL0; 0 keeps the parent's */
    uintptr_t parent_tid = 0;  /* CLONE_PARENT_SETTID destination */
    uintptr_t pidfd = 0;       /* CLONE_PIDFD destination */
    uintptr_t tls = 0;         /* CLONE_SETTLS value */
    uintptr_t child_tid = 0;   /* CLONE_CHILD_SETTID / CLEARTID word */
    uint64_t ns_flags = 0;     /* CLONE_NEW* ; CLONE_NEWTIME is clone3-only */
    int cgroup_fd = -1;        /* CLONE_INTO_CGROUP directory fd */
  };
  /* clone(2)/clone3(2): CLONE_THREAD makes a thread, otherwise a process. */
  [[nodiscard]] static KResult<int64_t> clone_args(TrapFrame& tf,
                                                   const CloneArgs& args);
  /* CLONE_THREAD: a thread of the caller (shared AS and fds). */
  [[nodiscard]] static KResult<int64_t> clone_thread(TrapFrame& tf,
                                                     const CloneArgs& args);

  /*
   * waitid(2) subset: P_PID / P_PIDFD with WEXITED. |infop_uaddr| is a
   * DaveosSiginfo* (may be 0).
   */
  [[nodiscard]] static KResult<int64_t> waitid_el0(int idtype, uint32_t id,
                                                   uintptr_t infop_uaddr,
                                                   int options);

  [[nodiscard]] static KResult<int> pidfd_open(uint32_t pid, unsigned flags);
  [[nodiscard]] static KStatus pidfd_send_signal(int pidfd, int sig);
  /* Duplicate |targetfd| from the process referred to by |pidfd|. */
  [[nodiscard]] static KResult<int> pidfd_getfd(int pidfd, int targetfd,
                                                unsigned flags);
  /*
   * Duplicate each fd in the user array from the process |pidfd| refers to.
   * On success the array is overwritten with the new local descriptors
   * (close-on-exec). On failure the array is left unchanged and no new
   * descriptor is kept.
   */
  [[nodiscard]] static KStatus pidfd_getfds(int pidfd, uintptr_t fds_uaddr,
                                            size_t count, unsigned flags);

  /*
   * Replace this process's address space with an ELF loaded from VFS path
   * |path|. |argv_uaddr|/|envp_uaddr| are user pointers to NULL-terminated
   * char* arrays (either may be 0 for empty). On success rewrites |tf| /
   * SP_EL0 for the new image (argc/argv/envp on the user stack).
   */
  /* |image_file| executes that vnode (execveat AT_EMPTY_PATH) instead of
   * looking up |path|. |first_dir| is the directory for a relative
   * execveat path; shebang interpreters still resolve from the cwd. */
  [[nodiscard]] KStatus exec(const char* path, uintptr_t argv_uaddr,
                             uintptr_t envp_uaddr, TrapFrame& tf,
                             Vnode* image_file = nullptr,
                             Vnode* first_dir = nullptr)
      pre(path != nullptr);

  /* comm + /proc cmdline for a kernel-loaded image. Clears exe and environ. */
  void note_image_name(const char* name);

  /*
   * Reap a zombie. require_child: must be a child of Process::current.
   */
  [[nodiscard]] static KStatus wait(uint32_t pid, int* status_out,
                                    int require_child);

  static uint32_t wait_any(int* status_out, int require_child);

  /*
  /*
   * EL0 waitpid. Returns child pid, 0 if WNOHANG and nothing ready, KError on
   * failure, or KError::IoBlock if the caller must sched_block_switch
   * (waker fills tf->x[0]). |options|: WNOHANG | WUNTRACED | WCONTINUED.
   */
  [[nodiscard]] static KResult<int64_t> waitpid_el0(uint32_t pid,
                                                   uintptr_t status_uaddr,
                                                   int options = 0);

  static void destroy(Process& p);

  /*
   * Exit with code |code| or because of signal |sig|. Both mark the process a
   * zombie, free its user pages, and wake join/wait; the caller then
   * block-switches. do_exit() takes the waitpid-layout status directly.
   */
  void exit_with(int code);
  void exit_with_signal(int sig);
  void do_exit(int wait_status);
  /* Finish zombie publication after every thread has left its CPU. */
  void complete_exit();

  /*
   * Queue |sig| for |pid|. Fatal defaults terminate the target (self:
   * deferred to deliver_signals on syscall return). Caught signals stay
   * pending until delivery builds a user SigFrame.
   */
  [[nodiscard]] static KStatus kill(uint32_t pid, int sig,
                                    bool from_user = false);
  /* POSIX kill permission for user-originated signals. */
  [[nodiscard]] static bool signal_permitted(Process* target);

  /*
   * Queue |sig| for thread |tid| in process |tgid| (tgkill). sig 0 only
   * checks that the thread exists. SIGKILL, SIGSTOP, and SIGCONT stay
   * process-wide.
   */
  [[nodiscard]] static KStatus tkill(uint32_t tgid, uint32_t tid, int sig);
  [[nodiscard]] static KStatus tgsigqueue(uint32_t tgid, uint32_t tid, int sig,
                                          int32_t value);

  /* Queue |sig| for every live process whose controlling TTY is |rdev|. */
  static void signal_ctty(uint32_t rdev, int sig);

  /* True if Process::current has an unblocked pending signal that stops,
   * terminates, or invokes a user handler (discards pending ignored bits). */
  [[nodiscard]] static bool has_actionable_signal();

#if DAVEOS_CONFIG_BPF
  /* Record SECCOMP_RET_TRAP on the calling thread after ptrace entry.
   * Skip the syscall; preserve x0 (the first argument), x8 and the post-SVC
   * ELR. Run deliver_signals on the normal return path without restarting
   * the SVC or overwriting the handler's registers after delivery. */
  void seccomp_trap(TrapFrame& tf, uint16_t data);
#endif

  /*
   * Deliver one pending unmasked signal for the current process into |tf|.
   * If |restartable|, a caught handler with SA_RESTART rewinds ELR to the svc
   * and restores |orig_x0| as the first syscall argument.
   */
  [[nodiscard]] static SigDeliver deliver_signals(TrapFrame* tf,
                                                  bool restartable = false,
                                                  uint64_t orig_x0 = 0)
      pre(tf != nullptr);

  /* Install/query handler. Cannot change SIGKILL / SIGSTOP. */
  [[nodiscard]] static KStatus sigaction(int sig, uintptr_t act_uaddr,
                                         uintptr_t old_uaddr);

  /* Restore registers and signal mask from the SigFrame at user SP. */
  [[nodiscard]] static KStatus sigreturn(TrapFrame& tf);

  /* One coalesced instance (kill) or one queued value (sigqueue, timer). */
  void pend_coalesced(int sig);
  [[nodiscard]] bool pend_queued(int sig, int32_t value);
  /* Drop one pending instance of |sig|. False when nothing was pending. */
  [[nodiscard]] bool take_one(Thread* t, int sig, int32_t* value);
  /* Free every queued value for |sig| and clear the process pending bit. */
  void clear_sig_queue(int sig);
  void clear_sig_queues();
  /* First pending signal in |watch|, or 0. */
  [[nodiscard]] int poll_sigwait(uint64_t watch, int32_t* value);
  void begin_sigsuspend(uint64_t mask);
  void clear_timers();
  /* Charge one RLIMIT_SIGPENDING slot for this process's real uid. */
  [[nodiscard]] bool sigpending_try_charge();
  void sigpending_uncharge();
  /* Charge one scheduler tick against ITIMER_VIRTUAL (user time, from_el0) and
   * ITIMER_PROF (any process tick); pends SIGVTALRM / SIGPROF when they fire. */
  void tick_itimers(bool from_el0);
  [[nodiscard]] static KStatus setitimer(int which, uintptr_t neu_uaddr,
                                         uintptr_t old_uaddr);
  [[nodiscard]] static KStatus getitimer(int which, uintptr_t cur_uaddr);
  [[nodiscard]] static KStatus timer_create(int clockid, uintptr_t sev_uaddr,
                                            uintptr_t id_uaddr);
  [[nodiscard]] static KStatus timer_settime(int id, int flags,
                                             uintptr_t neu_uaddr,
                                             uintptr_t old_uaddr);
  [[nodiscard]] static KStatus timer_gettime(int id, uintptr_t cur_uaddr);
  [[nodiscard]] static KStatus timer_delete(int id);
  [[nodiscard]] static int64_t timer_getoverrun(int id);
  [[nodiscard]] static KStatus sigqueue(uint32_t pid, int sig, int32_t value);
  /* Soonest armed itimer or POSIX timer, or UINT64_MAX. */
  [[nodiscard]] static uint64_t next_timer_deadline_ns();
  static void service_timers(uint64_t now_mono_ns);
  static void each_live(void (*fn)(Process* p));

  /* Block/unblock/set the process signal mask (KILL/STOP bits ignored). */
  [[nodiscard]] static KStatus sigprocmask(int how, uintptr_t set_uaddr,
                                           uintptr_t old_uaddr);

  /* Install/query the current thread's alternate signal stack. */
  [[nodiscard]] static KStatus sigaltstack(uintptr_t ss_uaddr,
                                           uintptr_t old_uaddr);

  /*
   * Copy up to |max| process-table rows into a user DaveOsProcInfo[].
   * Returns the number of entries written.
   */
  [[nodiscard]] static KResult<int> getprocs(uintptr_t buf_uaddr, int max);

  /* Set/query the program break. |new_brk|==0 queries. */
  [[nodiscard]] KResult<int64_t> brk(uintptr_t new_brk);

  /* mmap: anonymous (private or shared), MAP_PRIVATE file, or MAP_SHARED. */
  [[nodiscard]] KResult<int64_t> mmap(uintptr_t addr, size_t len, int prot,
                                      int flags, int fd, int64_t offset);

  /*
   * MAP_SHARED the whole vnode into this address space. A process that
   * already has it (including a fork) gets the existing base.
   */
  [[nodiscard]] KResult<uintptr_t> map_shared_vnode(Vnode* vn, size_t len);
  [[nodiscard]] uintptr_t shared_vnode_base(const Vnode* vn) const;
  /* Map SysV shm pages. |fixed| uses |addr|; |remap| replaces an existing map. */
  [[nodiscard]] KResult<uintptr_t> map_shm_vnode(Vnode* vn, uintptr_t addr,
                                                 size_t len, int prot,
                                                 bool fixed, bool remap);

  /* Unmap a range previously returned by mmap/brk growth. */
  [[nodiscard]] KStatus munmap(uintptr_t addr, size_t len);

  /* Change permissions on an already-mapped user range (page-aligned addr). */
  [[nodiscard]] KStatus mprotect(uintptr_t addr, size_t len, int prot);

  /* Write shared file pages back. An unmapped address is ENOMEM. */
  [[nodiscard]] KStatus msync(uintptr_t addr, size_t len, int flags);

  /* posix_madvise(3). An unmapped address is ENOMEM. */
  [[nodiscard]] KStatus madvise(uintptr_t addr, size_t len, int advice);

  /* mincore(2) for the page at |va|: 1 when it is in memory, 0 when the next
   * touch faults it in. An unmapped address is ENOMEM. */
  [[nodiscard]] KResult<uint8_t> page_in_core(uintptr_t va) const;

  /* MCL_ONFAULT: lock the page a handled fault just made private. */
  [[nodiscard]] KStatus note_onfault_lock(uintptr_t va);

  void free_shared_maps();
  [[nodiscard]] KStatus copy_shared_maps_from(const Process* src);
  void trim_shared_maps(uintptr_t start, uintptr_t end);
  [[nodiscard]] KStatus remember_shared_file(uintptr_t start, uintptr_t end,
                                             size_t file_off, Vnode* vn,
                                             bool may_write = true);
  /* True when a MAP_SHARED mapping of |vn| is currently writable. */
  [[nodiscard]] bool writable_shared_file(const Vnode* vn) const;

  /* MAP_PRIVATE file maps: no frames until a fault reads the file. */
  void free_private_maps();
  [[nodiscard]] KStatus copy_private_maps_from(const Process* src);
  void trim_private_maps(uintptr_t start, uintptr_t end);
  [[nodiscard]] KStatus remember_private_file(uintptr_t start, uintptr_t end,
                                              size_t file_off, Vnode* vn);
  [[nodiscard]] bool private_file_at(uintptr_t va) const;
  [[nodiscard]] DaveOsExecProfile exec_profile(bool finish);
  /* Copy the demand-fill page bitmap for the profiled executable mapping. */
  [[nodiscard]] KResult<size_t> exec_touchmap(uintptr_t user_buf, size_t cap);
  /* Touch only file-backed ranges before taking a filesystem lock or
   * locking the process's resident pages. */
  [[nodiscard]] KStatus prefault_files(uintptr_t start, uintptr_t end,
                                       bool text_only = false);
  /* Install the file page at |va| if a private file map covers it. */
  [[nodiscard]] KStatus ensure_file_page(uintptr_t va, bool writing,
                                         bool instruction = false,
                                         bool record_touch = true,
                                         uintptr_t clip_end = 0,
                                         uint32_t trace_tid = 0);
  [[nodiscard]] VmmFault handle_user_fault(uintptr_t far, uint64_t esr);

  /* Charge new accounted VMAs, or release commit after a VMA shrinks. */
  [[nodiscard]] KStatus account_new_charge();
  void sync_commit_down();
  void drop_commit();
  /* Unmap [start, end), drop file records, and release commit. */
  void drop_mapping(uintptr_t start, uintptr_t end);

  /*
   * mlock / munlock / mlockall / munlockall — prefault pages, mark LOCKED,
   * and (with MCL_CURRENT) commit the stack and disable further stack growth /
   * COW faults so RT work never takes a demand path.
   */
  [[nodiscard]] KStatus mlock(uintptr_t addr, size_t len);
  [[nodiscard]] KStatus munlock(uintptr_t addr, size_t len);
  [[nodiscard]] KStatus mlockall(int flags);
  [[nodiscard]] KStatus munlockall();

  [[nodiscard]] VmPolicy vm_policy() const {
    return mm_ ? mm_->policy : VmPolicy{};
  }

  /* Dynamic linker: dlopen / dlsym / dlclose (handles are load_bias cookies). */
  [[nodiscard]] static KResult<int64_t> dlopen(uintptr_t path_uaddr, int flags);
  [[nodiscard]] static KResult<int64_t> dlsym(uintptr_t handle,
                                             uintptr_t name_uaddr);
  /* |info_uaddr| is a DaveOsDlcloseInfo, or 0 to finish an unload.
   * Returns 0 when the reference is dropped, 1 when the caller must run
   * fini and call again with a null info pointer. */
  [[nodiscard]] static KResult<int64_t> dlclose(uintptr_t handle,
                                               uintptr_t info_uaddr);
  [[nodiscard]] static KResult<int64_t> dlregister(uintptr_t path_uaddr,
                                                   uintptr_t bias,
                                                   uintptr_t map_start,
                                                   uintptr_t map_end);
  /* Copy link-map entry |index| to the user DaveOsDlPhdr at |out_uaddr|. */
  [[nodiscard]] static KResult<int64_t> dliterate(int64_t index,
                                                  uintptr_t out_uaddr);

  /*
   * Guest thread syscalls (DaveCC DAVE_SYS_THREAD_* / ADDR_*).
   * CREATE returns a unique tid; JOIN/DETACH require a sibling's tid.
   * |attr_uaddr| is a DaveOsThreadCreate, or 0 for the historical defaults.
   */
  [[nodiscard]] static KResult<int64_t> thread_create(uintptr_t fn,
                                                      uintptr_t arg,
                                                      uintptr_t tls_init_fn,
                                                      uintptr_t tls_fini_fn,
                                                      uintptr_t attr_uaddr);
  [[nodiscard]] static KStatus thread_join(uint32_t tid,
                                           uintptr_t result_uaddr);
  [[nodiscard]] static KStatus thread_detach(uint32_t tid);
  /* Wake |tid| in the calling process if it is blocked in a wait. */
  [[nodiscard]] static int64_t thread_kick(uint32_t tid);
  /* Worker THREAD_EXIT. Last live thread (or main) becomes process exit. */
  static void thread_exit(int status, bool thread_only = false);
  [[nodiscard]] static KResult<int64_t> addr_wait(uintptr_t addr,
                                                  uintptr_t expected_uaddr,
                                                  size_t size,
                                                  int64_t timeout_us);
  [[nodiscard]] static KResult<int64_t> addr_wake(uintptr_t addr, int wake_all);
  /*
   * Linux futex(2) FUTEX_WAIT / FUTEX_WAKE on the same parking as ADDR_WAIT.
   * A private page is keyed by its virtual address and only this process's
   * threads are woken. A MAP_SHARED page is keyed by the physical address of
   * the word, so a waiter in another process sharing that page is woken too.
   * |cross| is false for FUTEX_PRIVATE (always the virtual key). futex_wait
   * returns 1 for an immediate (zero) timeout on a matching word; IoBlock
   * when parked.
   */
  [[nodiscard]] static KResult<int64_t> futex_wait(uintptr_t uaddr,
                                                   uint32_t val,
                                                   int64_t timeout_us,
                                                   bool cross,
                                                   uint32_t mask = ~uint32_t{0});
  [[nodiscard]] static KResult<int64_t> futex_wake(uintptr_t uaddr,
                                                   int64_t max_wake,
                                                   bool cross,
                                                   uint32_t mask = ~uint32_t{0});

  [[nodiscard]] Thread* find_thread(uint32_t tid) const;
  [[nodiscard]] static Thread* find_visible_thread(uint32_t tid);
  [[nodiscard]] uint32_t live_thread_count() const { return live_threads; }

  /*
   * Linux-like prlimit64(2) for |pid| (0 = current). Only the calling
   * process may change its own limits; other pids are rejected.
   */
  [[nodiscard]] static KStatus prlimit64(uint32_t pid, int resource,
                                         uintptr_t new_uaddr,
                                         uintptr_t old_uaddr);

  /*
   * Non-trivial (embeds FdTable). Owned exclusively by the process table
   * (vector of unique_ptr, capped by pid_max()); parent/children/current
   * are non-owning observers.
   */
  Process() = default;
  ~Process();

  void init_rlimits();

  Process* parent = nullptr;
  Process* children = nullptr; /* singly-linked via sibling */
  Process* sibling = nullptr;
  /*
   * threads: all EL0 TCBs for this process (intrusive via Thread::proc_next).
   * thread: main / primary TCB (also on the list); kept for call sites that
   * still mean "the initial thread".
   */
  Thread* threads = nullptr;
  Thread* thread = nullptr;
  uint32_t live_threads = 0;
  std::atomic<uint32_t> refs_{1};
  /* Set by exit/kill while sibling threads are still leaving their CPUs. */
  bool exiting_ = false;
  /* exec waits here until kill_others siblings have finished. */
  Thread* exit_waiter_ = nullptr;
  uint32_t vfork_waiter_tid_ = 0;  // Calling thread in the original parent.
  void finish_vfork();
  Thread* joiner = nullptr;      /* kernel thread blocked in Process::join */
  /* pin()/unpin() state, guarded by g_process_pin_lock (process.cc). While
   * pins_ > 0, reap teardown is deferred until the last unpin(). */
  uint32_t pins_ = 0;
  bool reap_pending_ = false;       /* proc_reap phase 1 has run */
  bool teardown_claimed_ = false;   /* someone owns proc_teardown() */
  Thread* wait_thread = nullptr; /* parent blocked in waitpid/waitid */
  uint32_t wait_pid = 0;         /* 0 = any child */
  int wait_options = 0;          /* WNOHANG | WUNTRACED | WCONTINUED */
  uintptr_t wait_status_uaddr = 0;
  uintptr_t wait_infop_uaddr = 0; /* waitid: DaveosSiginfo* (0 = waitpid) */
  class PidFd* pidfds_ = nullptr; /* intrusive PidFd watchers */
  uint32_t id = 0;
  ProcState state = PROC_LIVE;
  int exit_status = 0; /* waitpid layout: PROC_WAIT_EXITED / PROC_WAIT_SIGNALED */
  /* Signal delivered to the parent on exit. 0 means none. */
  uint8_t exit_signal_ = DAVEOS_SIGCHLD;
  char name[16]{}; /* short label for ps (exec basename / "user") */
  /* /proc/PID/exe, NUL-separated cmdline, NUL-separated environ. */
  std::string exe_path_;
  std::string cmdline_;
  std::string environ_;
  AddrSpace as;
  FdTable fds;
  KRefPtr<Vnode> proc_fd_dir_;
  KRefPtr<Vnode> proc_fdinfo_dir_;
  uint64_t sig_pending = 0; /* process-directed; bit (N-1) => signal N */
  int16_t oom_score_adj = 0; /* [-1000, 1000]; -1000 disables OOM kill */
  bool service_driver = false; /* attached to a kernel service endpoint */
  /* After this the OOM killer stops waiting for an exit; 0 = not dying. */
  uint64_t oom_give_up_ns = 0;
  uint64_t sig_mask = 0;    /* mirror of the main thread's blocked set */
  /* sa_handler per signal: 0=DFL, 1=IGN, else user PC. [0] unused. */
  uint64_t sig_handler[DAVEOS_NSIG]{};
  uint64_t sig_sa_mask[DAVEOS_NSIG]{};
  uint32_t sig_sa_flags[DAVEOS_NSIG]{};
  /* Queued values per signal (sigqueue / RT kill / timer fire). Classic kill
   * only sets sig_pending. Each node charges one RLIMIT_SIGPENDING slot. */
  struct SigQueueNode {
    std::unique_ptr<SigQueueNode> next;
    int32_t value = 0;
  };
  std::unique_ptr<SigQueueNode> sig_q_head_[DAVEOS_NSIG]{};
  SigQueueNode* sig_q_tail_[DAVEOS_NSIG]{};
  size_t sig_queued_ = 0;
  /* ITIMER_REAL, deadlines in monotonic nanoseconds. 0 is disarmed. */
  uint64_t it_real_next_ns_ = 0;
  uint64_t it_real_interval_ns_ = 0;
  /* Charged under the scheduler lock, including ticks of exited threads. */
  uint64_t cpu_ticks = 0;
  /* ITIMER_VIRTUAL / ITIMER_PROF, counted down by the scheduler tick (not the
   * wall-clock timer IRQ). remain 0 is disarmed; interval 0 is one-shot. */
  uint64_t it_virt_remain_ns_ = 0;
  uint64_t it_virt_interval_ns_ = 0;
  uint64_t it_prof_remain_ns_ = 0;
  uint64_t it_prof_interval_ns_ = 0;
  static constexpr int kPosixTimerMax = DAVEOS_POSIX_TIMER_MAX;
  struct PosixTimer {
    bool used = false;
    int clock = 0;
    int sig = 0;
    int32_t value = 0;
    uint64_t next_ns = 0;
    uint64_t interval_ns = 0;
    int overrun = 0;
  };
  std::vector<PosixTimer> ptimers_;
  size_t posix_timer_count_ = 0;
  /* Queued signal values + live POSIX timers held by this process (uid sum). */
  size_t sigpending_held_ = 0;
  uintptr_t entry = 0;
  uintptr_t stack_top = 0;
  /* Copy of the exec auxiliary vector, exposed as /proc/PID/auxv. */
  std::vector<uint64_t> auxv_;
  // The file fault records, allocation cursors and policy must follow the
  // page tables, including when a CLONE_VM child changes a mapping.
  struct Memory {
    explicit Memory(Process* first);
    ~Memory();
    Process* owner;
    uintptr_t brk_start = USER_HEAP_BASE;
    uintptr_t brk_cur = USER_HEAP_BASE;
    uintptr_t mmap_next = USER_MMAP_BASE;
    uint64_t locked = 0;
    VmPolicy policy;
    std::unique_ptr<SharedFileMap> shared_maps;
    std::unique_ptr<PrivateFileMap> private_maps;
  };
  // The first member carries the single commit charge. The last member
  // destroys the records. Exec detaches only after committing its new image.
  Memory* mm_ = nullptr;
  Process* mm_next_ = nullptr;
  void leave_mm(Memory* mm);
  // An exec loader can sleep or be killed. Keep the prior image reachable
  // from teardown, not solely from the exec syscall's kernel stack.
  Memory* exec_old_mm_ = nullptr;
  AddrSpace exec_old_as_;
  void finish_exec_memory(bool commit);
  bool linux_abi = false; /* Main ELF requested the Linux interpreter. */
  uintptr_t dso_next = 0;           /* next USER_DSO_BASE bump for dlopen */
  struct DynObject* dyn_objects = nullptr; /* link map order (DynLoad) */
  /* Fast lookup indexes over dyn_objects (cookie handle / basename). */
  std::unordered_map<uintptr_t, DynObject*> dyn_by_cookie;
  std::unordered_map<std::string, DynObject*> dyn_by_name;
  /* PT_TLS template (memsz==0 ⇒ no TLS). filesz bytes at tls_file_off in ELF. */
  size_t tls_memsz = 0;
  size_t tls_filesz = 0;
  size_t tls_align = 16;
  size_t tls_file_off = 0;
  const uint8_t* tls_image = nullptr; /* non-owning view of loaded ELF bytes */
  size_t tls_image_len = 0;
  /* Static TLS image set by DAVEOS_SYS_SET_TP (main + DSOs, laid out from
   * TP+16). New thread blocks are initialized from this user buffer. 0 = use
   * the PT_TLS template above. */
  uintptr_t tls_init_user = 0;
  size_t tls_init_len = 0;
  DaveOsRlimit rlimits[DAVEOS_RLIMIT_NLIMITS]{};
  SyscallAllow syscall_allow{};
  uint64_t locked_bytes_ = 0;
  size_t commit_bytes_ = 0;      /* this process's share of Committed_AS */
  /* Session / process-group / controlling tty (0 = none). */
  uint32_t sid_ = 0;
  uint32_t pgid_ = 0;
  uint32_t ctty_rdev_ = 0;
  /* Job-control stop/continue reporting for waitpid(WUNTRACED/WCONTINUED). */
  int stop_sig_ = 0;           /* signal that stopped us (while PROC_STOPPED) */
  bool stop_wait_reported_ = false;
  bool cont_wait_pending_ = false;
  /* Tracer-owned attachments, including exits not yet consumed by wait4. */
  PtraceLink* attachments = nullptr;
  /* Process-wide TRACEME and inherited fork tracing. */
  bool has_traced_processes_ = false;
  Process* tracer_ = nullptr;
  uint32_t ptrace_options_ = 0;
  uint64_t ptrace_eventmsg_ = 0;
  uint8_t ptrace_event_ = 0;
  bool ptrace_stop_ = false; /* stop reported to tracer (vs job-control) */
  bool ptrace_syscall_ = false; /* PTRACE_SYSCALL: stop at syscall entry/exit */
  Thread* ptrace_syscall_thread_ = nullptr; /* thread whose frame GETREGSET reads */
  bool ptrace_exit_pending_ = false; /* TRACEEXIT stop; CONT finishes exit */
  /* Signal the tracer passed on resume. It is delivered, not reported again. */
  int ptrace_injected_sig_ = 0;
  int ptrace_exit_code_ = 0; /* waitpid-layout status stashed for TRACEEXIT */

  /* Complete exit after a TRACEEXIT stop (called from ptrace CONT). */
  static void ptrace_finish_exit(Process* p);
  /* Real / effective / saved UIDs and GIDs (boot as root). */
  uint32_t ruid_ = 0;
  uint32_t euid_ = 0;
  uint32_t suid_ = 0;
  uint32_t rgid_ = 0;
  uint32_t egid_ = 0;
  uint32_t sgid_ = 0;
  uint32_t ngroups_ = 0;
  uint32_t groups_[k_ngroups_max]{};
  /*
   * Capabilities: bit N is capability N. The root process starts with every
   * bit permitted and effective. uid changes (CapsFollowUidChange) and exec
   * (ExecCapabilities) recompute them, as Linux does.
   */
  uint64_t cap_eff_ = kCapAllBits;
  uint64_t cap_perm_ = kCapAllBits;
  uint64_t cap_inh_ = 0;
  uint64_t cap_amb_ = 0;
  uint32_t secbits_ = 0;
  bool dumpable_ = true;
  /* PR_SET/GET_TIMERSLACK: nanoseconds. Linux default is 50us. */
  uint64_t timer_slack_ns_ = 50000;
  /* PR_SET_CHILD_SUBREAPER: adopts orphaned descendants. Not inherited by fork. */
  bool child_subreaper_ = false;
  /* Cgroup membership. Null until the process is attached; cleared on exit. */
  Cgroup* cg_ = nullptr;
  Process* cg_next_ = nullptr;
  [[nodiscard]] Cgroup* cgroup() const { return cg_; }
  [[nodiscard]] size_t commit_bytes() const { return commit_bytes_; }

  /* Namespace set and pid-ns links. Owned by the process. */
  NsProxy ns_;
  std::array<PidLink, kMaxPidNsDepth> pid_links_{};
  size_t pid_link_count_ = 0;

  void clear_pid_links() { pid_link_count_ = 0; }
  [[nodiscard]] bool add_pid_link(PidLink link) {
    if (pid_link_count_ >= pid_links_.size()) {
      return false;
    }
    pid_links_[pid_link_count_++] = link;
    return true;
  }
  [[nodiscard]] std::span<const PidLink> pid_links() const {
    return std::span<const PidLink>(pid_links_.data(), pid_link_count_);
  }
};

