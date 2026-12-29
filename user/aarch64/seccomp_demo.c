/* DaveOS syscall() returns the raw Linux result, including negative errno. */
#include <errno.h>
#include <limits.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <syscall.h>
#include <ucontext.h>
#include <unistd.h>

_Static_assert(SYS_seccomp == 277 && AUDIT_ARCH_AARCH64 == 0xc00000b7U, "AArch64 ABI");
_Static_assert(sizeof(struct seccomp_data) == 64, "seccomp_data ABI");
_Static_assert(sizeof(struct sock_filter) == 8 && sizeof(struct sock_fprog) == 16,
               "classic BPF ABI");

#define SELF "/bin/demo/seccomp_demo"
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "seccomp FAIL line %d: %s\n", __LINE__, #x); \
  return 1; \
} } while (0)

#define LOAD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field))
#define RET(action) BPF_STMT(BPF_RET | BPF_K, action)
#define JEQ(value, yes, no) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, yes, no)

static long mode(void) {
  return syscall(SYS_prctl, PR_GET_SECCOMP, 0L, 0L, 0L, 0L);
}

static long no_privs(void) {
  return syscall(SYS_prctl, PR_GET_NO_NEW_PRIVS, 0L, 0L, 0L, 0L);
}

static long restrict_self(void) {
  return syscall(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L);
}

static long install(struct sock_filter* code, unsigned short count, unsigned flags) {
  struct sock_fprog prog = {count, code};
  return syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, flags, &prog);
}

static long rule(int nr, uint32_t action, unsigned flags) {
  struct sock_filter code[] = {LOAD(nr), JEQ(nr, 0, 1), RET(action), RET(SECCOMP_RET_ALLOW)};
  return install(code, COUNT(code), flags);
}

static int disabled(void) {
  struct sock_filter allow[] = {RET(SECCOMP_RET_ALLOW)};
  struct sock_fprog prog = {COUNT(allow), allow};
  uint32_t action = SECCOMP_RET_ALLOW;
  CHECK(restrict_self() == 0 && no_privs() == 1);
  CHECK(syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0L, &action) == -ENOSYS);
  CHECK(install(allow, COUNT(allow), 0) == -ENOSYS);
  CHECK(syscall(SYS_prctl, PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0L, 0L) == -EINVAL);
  CHECK(mode() == -EINVAL);
  puts("SECCOMP_OFF_OK");
  return 0;
}

static int probes(void) {
  uint32_t actions[] = {SECCOMP_RET_ALLOW, SECCOMP_RET_ERRNO, SECCOMP_RET_TRAP,
                        SECCOMP_RET_KILL_THREAD, SECCOMP_RET_KILL_PROCESS};
  for (size_t i = 0; i < COUNT(actions); ++i)
    CHECK(syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0L, &actions[i]) == 0);
  uint32_t unknown = 0x12340000U;
  CHECK(syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0L, &unknown) == -EOPNOTSUPP);
  CHECK(syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 1L, actions) == -EINVAL);
  CHECK(syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0L, NULL) == -EFAULT);
  CHECK(syscall(SYS_seccomp, 999, 0L, NULL) == -EINVAL);
  CHECK(syscall(SYS_prctl, PR_SET_SECCOMP, 99, 0L, 0L, 0L) == -EINVAL);
  CHECK(mode() == SECCOMP_MODE_DISABLED && no_privs() == 0);
  if (geteuid() == 0) CHECK(setuid(1000) == 0);
  struct sock_filter allow[] = {RET(SECCOMP_RET_ALLOW)};
  struct sock_fprog prog = {COUNT(allow), allow};
  CHECK(install(allow, COUNT(allow), 0) == -EACCES);
  CHECK(syscall(SYS_prctl, PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0L, 0L) == -EACCES);
  CHECK(restrict_self() == 0);
  CHECK(install(allow, COUNT(allow), 0x80000000U) == -EINVAL);
  CHECK(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, NULL) == -EFAULT);
  CHECK(syscall(SYS_prctl, PR_SET_SECCOMP, SECCOMP_MODE_FILTER, NULL, 0L, 0L) == -EFAULT);
  CHECK(install(NULL, 1, 0) == -EFAULT);
  CHECK(install(allow, 0, 0) == -EINVAL);
  CHECK(install(allow, BPF_MAXINSNS + 1, 0) == -EINVAL);

  struct sock_filter bad[] = {
      BPF_STMT(0xffff, 0),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 2),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, sizeof(struct seccomp_data)),
      BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 0),
      BPF_STMT(BPF_LD | BPF_MEM, 0),
      BPF_STMT(BPF_ST, BPF_MEMWORDS),
      BPF_STMT(BPF_JMP | BPF_JA, 0xffffffffU),
      JEQ(0, 1, 0),
      BPF_STMT(BPF_ALU | BPF_DIV | BPF_K, 0),
      BPF_STMT(BPF_ALU | BPF_LSH | BPF_K, 32),
  };
  struct sock_filter pair[] = {LOAD(nr), RET(SECCOMP_RET_ALLOW)};
  CHECK(install(pair, 1, 0) == -EINVAL);  /* falls off the end */
  for (size_t i = 0; i < COUNT(bad); ++i) {
    pair[0] = bad[i];
    CHECK(install(pair, COUNT(pair), 0) == -EINVAL);
  }
  struct sock_filter uninit[] = {
      LOAD(nr), JEQ(SYS_getpid, 1, 0), BPF_STMT(BPF_ST, 0),
      BPF_STMT(BPF_LD | BPF_MEM, 0), RET(SECCOMP_RET_ALLOW),
  };
  CHECK(install(uninit, COUNT(uninit), 0) == -EINVAL);
  CHECK(mode() == SECCOMP_MODE_DISABLED);
  /* A denied write must leave no data in the pipe. */
  int fd[2];
  CHECK(pipe(fd) == 0);
  struct sock_filter deny_write[] = {
      LOAD(nr), JEQ(SYS_write, 0, 3), LOAD(args[0]), JEQ(fd[1], 0, 1),
      RET(SECCOMP_RET_ERRNO | EPERM), RET(SECCOMP_RET_ALLOW),
  };
  prog.len = COUNT(deny_write);
  prog.filter = deny_write;
  CHECK(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0L, 0L) == 0);
  CHECK(prctl(PR_GET_SECCOMP, 0L, 0L, 0L, 0L) == SECCOMP_MODE_FILTER);
  CHECK(syscall(SYS_prctl, PR_SET_SECCOMP, SECCOMP_MODE_DISABLED, 0L, 0L, 0L) == -EINVAL);
  CHECK(mode() == SECCOMP_MODE_FILTER);
  CHECK(syscall(SYS_write, fd[1], "x", 1L) == -EPERM);
  char c;
  CHECK(close(fd[1]) == 0 && read(fd[0], &c, 1) == 0 && close(fd[0]) == 0);
  return 0;
}

/* The GPU process canonicalizes paths after installing its Linux policy.
 * The DaveOS-private canonicalization syscall must never be required. */
static int sandbox_realpath(void) {
  CHECK(restrict_self() == 0);
  CHECK(rule(SYS_FS_CANONICAL, SECCOMP_RET_ERRNO | EPERM, 0) == 0);
  char buf[PATH_MAX];
  CHECK(syscall(SYS_FS_CANONICAL, SELF, buf, sizeof(buf)) == -EPERM);
  CHECK(realpath("/bin//demo/./../demo/seccomp_demo", buf) == buf);
  CHECK(!strcmp(buf, SELF));
  CHECK(chdir("/tmp") == 0);
  CHECK(symlink("/bin/demo", "rp-absolute") == 0);
  CHECK(symlink("rp-absolute", "rp-relative") == 0);
  char* path = realpath("rp-relative/../demo/seccomp_demo", NULL);
  CHECK(path && !strcmp(path, SELF));
  free(path);
  CHECK(!realpath(SELF "/..", buf) && errno == ENOTDIR);
  CHECK(!realpath("rp-missing", buf) && errno == ENOENT);
  CHECK(unlink("rp-absolute") == 0);
  CHECK(symlink("rp-relative", "rp-absolute") == 0);
  CHECK(!realpath("rp-relative", buf) && errno == ELOOP);
  CHECK(unlink("rp-relative") == 0 && unlink("rp-absolute") == 0);
  return 0;
}

static int arithmetic(void) {
  /* getppid ignores its arguments. Exercise both halves of the last register,
   * unsigned jumps, scratch word 15, 32-bit wraparound and logical shift. */
  struct sock_filter code[] = {
      LOAD(nr), JEQ(SYS_getppid, 1, 0), RET(SECCOMP_RET_ALLOW),
      LOAD(arch), JEQ(AUDIT_ARCH_AARCH64, 1, 0), RET(SECCOMP_RET_ERRNO | EINVAL),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[5]) + 4),
      BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, 0x7fffffffU, 1, 0), RET(SECCOMP_RET_ALLOW),
      BPF_STMT(BPF_ST, 15), BPF_STMT(BPF_LDX | BPF_MEM, 15),
      LOAD(args[5]), BPF_STMT(BPF_ALU | BPF_ADD | BPF_X, 0),
      JEQ(0x80000000U, 1, 0), RET(SECCOMP_RET_ALLOW),
      BPF_STMT(BPF_ALU | BPF_RSH | BPF_K, 30),
      JEQ(2, 0, 1), RET(SECCOMP_RET_ERRNO | E2BIG), RET(SECCOMP_RET_ALLOW),
  };
  CHECK(restrict_self() == 0 && install(code, COUNT(code), 0) == 0);
  memset(code, 0, sizeof(code));  /* Only the installed snapshot may run. */
  CHECK(syscall(SYS_getppid, 0L, 0L, 0L, 0L, 0L, 0xfedcba9881234568UL) == -E2BIG);
  CHECK(syscall(SYS_getppid, 0L, 0L, 0L, 0L, 0L, 0xfedcba9881234569UL) > 0);
  CHECK(syscall(SYS_getppid, 0L, 0L, 0L, 0L, 0L, 0x7edcba9801234568UL) > 0);
  CHECK(syscall(SYS_getpid) > 0);
  return 0;
}

static volatile sig_atomic_t trapped;

static void on_trap(int sig, siginfo_t* info, void* context) {
  mcontext_t* mc = &((ucontext_t*)context)->uc_mcontext;
  if (sig == SIGSYS && info->si_signo == SIGSYS && info->si_code == SYS_SECCOMP &&
      info->si_errno == 0xbeef && info->si_syscall == SYS_getppid &&
      info->si_arch == AUDIT_ARCH_AARCH64 && mc->regs[8] == SYS_getppid &&
      info->si_call_addr == (void*)mc->pc && mc->pc >= 4 &&
      *(const uint32_t*)(mc->pc - 4) == 0xd4000001U) {  /* svc #0 */
    ++trapped;
  }
  mc->regs[0] = 0x12345678;
}

static int stacking(void) {
  struct sigaction sa = {0};
  sa.sa_sigaction = on_trap;
  sa.sa_flags = SA_SIGINFO;
  CHECK(sigaction(SIGSYS, &sa, NULL) == 0);
  CHECK(restrict_self() == 0);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | EACCES, 0) == 0);
  CHECK(syscall(SYS_getppid) == -EACCES);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | 0xffff, 0) == 0);
  CHECK(syscall(SYS_getppid) == -4095);  /* Linux caps errno at MAX_ERRNO. */
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | EPERM, 0) == 0);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ALLOW, 0) == 0);
  CHECK(syscall(SYS_getppid) == -EPERM);  /* newest data wins on a tie */
  CHECK(rule(SYS_getppid, SECCOMP_RET_TRAP | 0xbeef, 0) == 0);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | EINVAL, 0) == 0);
  for (int i = 1; i <= 2; ++i) {
    CHECK(syscall(SYS_getppid) == 0x12345678 && trapped == i);
    CHECK(syscall(SYS_getpid) > 0);
  }
  return 0;
}

static int stack_limit(void) {
  /* Linux charges four extra instructions per previous filter against 32768. */
  static struct sock_filter code[BPF_MAXINSNS];
  for (int i = 0; i < BPF_MAXINSNS; ++i) {
    code[i].code = BPF_RET | BPF_K;
    code[i].k = SECCOMP_RET_ALLOW;
  }
  CHECK(restrict_self() == 0);
  for (int i = 0; i < 7; ++i) CHECK(install(code, COUNT(code), 0) == 0);
  CHECK(install(code, COUNT(code), 0) == -ENOMEM);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | EACCES, 0) == 0);
  CHECK(syscall(SYS_getppid) == -EACCES);
  return 0;
}

static int inherited(void) {
  return mode() == SECCOMP_MODE_FILTER && no_privs() == 1 &&
         syscall(SYS_getppid) == -EACCES && syscall(SYS_getpid) > 0;
}

static int cloned(void* arg) {
  __atomic_store_n((int*)arg, inherited(), __ATOMIC_RELEASE);
  return 0;
}

static int inheritance(void) {
  CHECK(restrict_self() == 0);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | EACCES, 0) == 0);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    if (!inherited()) _exit(2);
    execl(SELF, SELF, "--inherited", (char*)NULL);
    _exit(3);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));

  static char stack[65536] __attribute__((aligned(16)));
  static int ok, tid;
  int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
              CLONE_SYSVSEM | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
  int child = clone(cloned, stack + sizeof(stack), flags, &ok, &tid, &tid);
  CHECK(child > 0);
  while (__atomic_load_n(&tid, __ATOMIC_ACQUIRE) != 0) {
    struct timespec timeout = {1, 0};
    long rc = syscall(SYS_futex, &tid, FUTEX_WAIT, child, &timeout, NULL, 0L);
    CHECK(rc == 0 || rc == -EAGAIN || rc == -EINTR);
  }
  CHECK(__atomic_load_n(&ok, __ATOMIC_ACQUIRE) && inherited());
  return 0;
}

static void* victim(void* arg) {
  int* stage = arg;
  *stage = 1;
  syscall(SYS_getppid);
  *stage = 2;
  return NULL;
}

static int kill_action(uint32_t action) {
  CHECK(restrict_self() == 0);
  CHECK(rule(SYS_getppid, action, 0) == 0);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | EPERM, 0) == 0);
  int stage = 0;
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, victim, &stage) == 0);
  CHECK(pthread_join(thread, NULL) == 0);
  CHECK(action == SECCOMP_RET_KILL_THREAD && stage == 1);
  CHECK(syscall(SYS_getpid) > 0 && mode() == SECCOMP_MODE_FILTER);
  return 0;
}

static int kill_thread(void) { return kill_action(SECCOMP_RET_KILL_THREAD); }
static int kill_process(void) { return kill_action(SECCOMP_RET_KILL_PROCESS); }

static int blocked_trap(void) {
  sigset_t blocked;
  sigemptyset(&blocked);
  sigaddset(&blocked, SIGSYS);
  CHECK(sigprocmask(SIG_BLOCK, &blocked, NULL) == 0);
  CHECK(restrict_self() == 0);
  CHECK(rule(SYS_getppid, SECCOMP_RET_TRAP, 0) == 0);
  syscall(SYS_getppid);
  return 1;  /* The synchronous signal cannot be deferred. */
}

/* One sibling is eligible for sync; the other installs an unrelated chain.
 * Rendezvous before each syscall observation, not on a timing assumption. */
static pthread_barrier_t ready, retry;
static long divergent_tid;

static void* sibling(void* arg) {
  int divergent = arg != NULL;
  int ok = mode() == SECCOMP_MODE_DISABLED && no_privs() == 0;
  if (divergent) {
    divergent_tid = syscall(SYS_gettid);
    ok = ok && restrict_self() == 0 && rule(SYS_getppid, SECCOMP_RET_ERRNO | EIO, 0) == 0;
  }
  pthread_barrier_wait(&ready);
  pthread_barrier_wait(&ready);
  ok = ok && syscall(SYS_getuid) >= 0;
  if (divergent) return ok && syscall(SYS_getppid) == -EIO ? NULL : (void*)1;
  ok = ok && mode() == SECCOMP_MODE_DISABLED && no_privs() == 0 && syscall(SYS_getppid) > 0;
  pthread_barrier_wait(&retry);
  pthread_barrier_wait(&retry);
  return ok && inherited() && syscall(SYS_getuid) == -EPERM ? NULL : (void*)1;
}

static int synchronize(void) {
  pthread_t first, second;
  CHECK(pthread_barrier_init(&ready, NULL, 3) == 0);
  CHECK(pthread_barrier_init(&retry, NULL, 2) == 0);
  CHECK(pthread_create(&first, NULL, sibling, NULL) == 0);
  CHECK(pthread_create(&second, NULL, sibling, (void*)1) == 0);
  pthread_barrier_wait(&ready);
  CHECK(restrict_self() == 0);
  CHECK(rule(SYS_getppid, SECCOMP_RET_ERRNO | EACCES, 0) == 0);
  CHECK(divergent_tid > 0);
  CHECK(rule(SYS_getuid, SECCOMP_RET_ERRNO | EPERM, SECCOMP_FILTER_FLAG_TSYNC) == divergent_tid);
  CHECK(rule(SYS_getuid, SECCOMP_RET_ERRNO | EPERM, SECCOMP_FILTER_FLAG_TSYNC |
             SECCOMP_FILTER_FLAG_TSYNC_ESRCH) == -ESRCH);
  CHECK(rule(SYS_getuid, SECCOMP_RET_ERRNO | EPERM,
             SECCOMP_FILTER_FLAG_TSYNC | SECCOMP_FILTER_FLAG_TSYNC_ESRCH) == -ESRCH);
  CHECK(inherited() && syscall(SYS_getuid) >= 0);
  pthread_barrier_wait(&ready);
  void* result;
  CHECK(pthread_join(second, &result) == 0 && result == NULL);
  pthread_barrier_wait(&retry);
  CHECK(rule(SYS_getuid, SECCOMP_RET_ERRNO | EPERM, SECCOMP_FILTER_FLAG_TSYNC) == 0);
  CHECK(inherited() && syscall(SYS_getuid) == -EPERM);
  pthread_barrier_wait(&retry);
  CHECK(pthread_join(first, &result) == 0 && result == NULL);
  CHECK(pthread_barrier_destroy(&ready) == 0 && pthread_barrier_destroy(&retry) == 0);
  CHECK(inherited() && syscall(SYS_getuid) == -EPERM);
  return 0;
}

/* Filters are irreversible. Isolate each case, reap all children, and verify
 * the parent stays clean as the kernel recycles thread and process slots. */
static int run(int (*test)(void), int signal) {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (!pid) _exit(test());
  int status;
  CHECK(waitpid(pid, &status, 0) == pid);
  if (signal) {
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == signal);
  } else {
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
  }
  CHECK(mode() == SECCOMP_MODE_DISABLED && no_privs() == 0 && syscall(SYS_getppid) > 0);
  return 0;
}

int main(int argc, char** argv) {
  if (argc == 2 && !strcmp(argv[1], "--bpf-off")) return disabled();
  if (argc == 2 && !strcmp(argv[1], "--inherited")) return !inherited();
  CHECK(argc == 1);
  CHECK(run(probes, 0) == 0);
  CHECK(run(sandbox_realpath, 0) == 0);
  CHECK(run(arithmetic, 0) == 0);
  CHECK(run(stacking, 0) == 0);
  CHECK(run(kill_thread, 0) == 0);
  CHECK(run(kill_process, SIGSYS) == 0);
  CHECK(run(blocked_trap, SIGSYS) == 0);
  CHECK(run(inheritance, 0) == 0);
  CHECK(run(synchronize, 0) == 0);
  CHECK(run(stack_limit, 0) == 0);
  CHECK(run(probes, 0) == 0);
  puts("SECCOMP_OK");
  return 0;
}
