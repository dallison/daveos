/*
 * Smoke: TRACEME + PEEK/GETREGSET/CONT, TRACEFORK + GETEVENTMSG, SINGLESTEP.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/socket.h> /* struct iovec */
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

static volatile uint64_t g_marker = 0xDADBEEFCAFEULL;

static int fail(int code) {
  char buf[24];
  int n = 0;
  buf[n++] = 'f';
  buf[n++] = 'a';
  buf[n++] = 'i';
  buf[n++] = 'l';
  buf[n++] = ' ';
  if (code >= 10) {
    buf[n++] = (char)('0' + (code / 10) % 10);
  }
  buf[n++] = (char)('0' + code % 10);
  buf[n++] = '\n';
  (void)write(1, buf, (size_t)n);
  return code;
}

static int wait_stopped(pid_t pid, int* status_out) {
  int st = 0;
  pid_t got = waitpid(pid, &st, WUNTRACED);
  if (got != pid) {
    return -1;
  }
  if (!WIFSTOPPED(st)) {
    return -2;
  }
  if (status_out) {
    *status_out = st;
  }
  return 0;
}

static int test_traceme_peek_regs(void) {
  pid_t kid = fork();
  if (kid < 0) {
    return fail(10);
  }
  if (kid == 0) {
    if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0) {
      _exit(11);
    }
    raise(SIGSTOP);
    _exit(0);
  }

  int st = 0;
  if (wait_stopped(kid, &st) != 0) {
    return fail(12);
  }
  if (WSTOPSIG(st) != SIGSTOP) {
    return fail(13);
  }

  long word = ptrace(PTRACE_PEEKDATA, kid, (void*)&g_marker, 0);
  if ((uint64_t)word != g_marker) {
    return fail(14);
  }

  struct user_pt_regs regs;
  memset(&regs, 0, sizeof(regs));
  struct iovec iov;
  iov.iov_base = &regs;
  iov.iov_len = sizeof(regs);
  if (ptrace(PTRACE_GETREGSET, kid, (void*)(intptr_t)NT_PRSTATUS, &iov) != 0) {
    return fail(15);
  }
  if (regs.pc == 0) {
    return fail(16);
  }

  if (ptrace(PTRACE_CONT, kid, 0, 0) != 0) {
    return fail(17);
  }
  if (waitpid(kid, &st, 0) != kid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    return fail(18);
  }
  return 0;
}

static int test_tracefork(void) {
  pid_t kid = fork();
  if (kid < 0) {
    return fail(20);
  }
  if (kid == 0) {
    if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0) {
      _exit(21);
    }
    raise(SIGSTOP);
    pid_t g = fork();
    if (g < 0) {
      _exit(22);
    }
    if (g == 0) {
      _exit(0);
    }
    int gst = 0;
    (void)waitpid(g, &gst, 0);
    _exit(0);
  }

  int st = 0;
  if (wait_stopped(kid, &st) != 0) {
    return fail(23);
  }
  if (ptrace(PTRACE_SETOPTIONS, kid, 0,
             (void*)(intptr_t)(PTRACE_O_TRACEFORK | PTRACE_O_TRACEEXEC)) != 0) {
    return fail(24);
  }
  if (ptrace(PTRACE_CONT, kid, 0, 0) != 0) {
    return fail(25);
  }

  if (wait_stopped(kid, &st) != 0) {
    return fail(26);
  }
  if (WSTOPSIG(st) != SIGTRAP) {
    return fail(27);
  }
  int event = (st >> 16) & 0xff;
  if (event != PTRACE_EVENT_FORK) {
    return fail(28);
  }
  unsigned long msg = 0;
  if (ptrace(PTRACE_GETEVENTMSG, kid, 0, &msg) != 0 || msg == 0) {
    return fail(29);
  }
  pid_t grand = (pid_t)msg;

  /* Child of traced fork is auto-attached and stopped. */
  if (wait_stopped(grand, &st) != 0) {
    return fail(30);
  }
  if (ptrace(PTRACE_CONT, grand, 0, 0) != 0) {
    return fail(31);
  }
  if (ptrace(PTRACE_CONT, kid, 0, 0) != 0) {
    return fail(32);
  }
  /* Kid reaps grand; tracer only waits for the direct child. */
  if (waitpid(kid, &st, 0) != kid || !WIFEXITED(st)) {
    return fail(33);
  }
  return 0;
}

/* One instruction; parent SINGLESTEPs across it. */
static void step_target(void) {
  __asm__ volatile("nop");
}

static int test_singlestep(void) {
  pid_t kid = fork();
  if (kid < 0) {
    return fail(40);
  }
  if (kid == 0) {
    if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0) {
      _exit(41);
    }
    raise(SIGSTOP);
    for (;;) {
      step_target();
    }
  }

  int st = 0;
  if (wait_stopped(kid, &st) != 0) {
    return fail(42);
  }

  struct user_pt_regs before;
  memset(&before, 0, sizeof(before));
  struct iovec iov;
  iov.iov_base = &before;
  iov.iov_len = sizeof(before);
  if (ptrace(PTRACE_GETREGSET, kid, (void*)(intptr_t)NT_PRSTATUS, &iov) != 0) {
    return fail(43);
  }
  before.pc = (unsigned long long)(uintptr_t)step_target;
  iov.iov_base = &before;
  iov.iov_len = sizeof(before);
  if (ptrace(PTRACE_SETREGSET, kid, (void*)(intptr_t)NT_PRSTATUS, &iov) != 0) {
    return fail(44);
  }
  if (ptrace(PTRACE_SINGLESTEP, kid, 0, 0) != 0) {
    return fail(45);
  }
  if (wait_stopped(kid, &st) != 0) {
    return fail(46);
  }
  if (WSTOPSIG(st) != SIGTRAP) {
    return fail(47);
  }
  struct user_pt_regs after;
  memset(&after, 0, sizeof(after));
  iov.iov_base = &after;
  iov.iov_len = sizeof(after);
  if (ptrace(PTRACE_GETREGSET, kid, (void*)(intptr_t)NT_PRSTATUS, &iov) != 0) {
    return fail(48);
  }
  if (after.pc != before.pc + 4) {
    return fail(49);
  }
  if (ptrace(PTRACE_KILL, kid, 0, 0) != 0) {
    return fail(50);
  }
  (void)waitpid(kid, &st, 0);
  return 0;
}

/* Leader and worker share memory, but have distinct TIDs, stacks and TLS.
 * Exercise both a running target and a target blocked in pipe read. */
static int replies[2], commands[2], gate[2];
static int go;

static void* worker(void* arg) {
  pid_t tid = (pid_t)syscall(SYS_gettid);
  if (write(replies[1], &tid, sizeof(tid)) != sizeof(tid)) _exit(70);
  if (arg) {
    while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) step_target();
  } else {
    char c;
    if (read(gate[0], &c, 1) != 1 || c != 'x') _exit(71);
  }
  if (write(replies[1], "w", 1) != 1) _exit(72);
  return NULL;
}

static int read_regs(pid_t tid, struct user_pt_regs* regs, uint64_t* tls) {
  struct iovec iov = {regs, sizeof(*regs)};
  if (ptrace(PTRACE_GETREGSET, tid, (void*)NT_PRSTATUS, &iov) ||
      !regs->pc || !regs->sp || iov.iov_len != sizeof(*regs)) return -1;
  iov.iov_base = tls;
  iov.iov_len = sizeof(*tls);
  return ptrace(PTRACE_GETREGSET, tid, (void*)0x401 /* NT_ARM_TLS */, &iov);
}

static int clone_worker(void* arg) {
  worker(arg);
  return 0;
}

static int test_attach(int spin) {
  if (pipe(replies) || pipe(commands) || pipe(gate)) return fail(51);
  pid_t kid = fork();
  if (kid < 0) return fail(52);
  char c;
  if (!kid) {
    pthread_t thr;
    static char stack[65536] __attribute__((aligned(16)));
    static int live_tid;
    if (spin) {
      int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                  CLONE_THREAD | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
      if (clone(clone_worker, stack + sizeof(stack), flags, &go, &live_tid,
                &live_tid) <= 0) _exit(73);
    } else if (pthread_create(&thr, NULL, worker, NULL)) {
      _exit(73);
    }
    if (read(commands[0], &c, 1) != 1 || c != 'a') _exit(74);
    if (write(replies[1], "a", 1) != 1) _exit(75);
    if (read(commands[0], &c, 1) != 1 || c != 'b') _exit(76);
    __atomic_store_n(&go, 1, __ATOMIC_RELEASE);
    if (!spin && write(gate[1], "x", 1) != 1) _exit(77);
    if (write(replies[1], "b", 1) != 1) _exit(78);
    if (spin) {
      while (__atomic_load_n(&live_tid, __ATOMIC_ACQUIRE)) sched_yield();
    } else if (pthread_join(thr, NULL)) {
      _exit(78);
    }
    _exit(0);
  }
  int st;
  pid_t tid;
  if (read(replies[0], &tid, sizeof(tid)) != sizeof(tid) || tid <= 0 ||
      tid == kid || tid == getpid()) return fail(53);
  if (!spin) {
    /* A non-parent debugger exiting without DETACH must release its hold. */
    pid_t debugger = fork();
    if (debugger < 0) return fail(54);
    if (!debugger) {
      if (ptrace(PTRACE_ATTACH, tid, 0, 0) || wait_stopped(tid, NULL)) _exit(79);
      _exit(0);
    }
    if (waitpid(debugger, &st, 0) != debugger || st) return fail(55);
  }
  if (ptrace(PTRACE_ATTACH, tid, 0, 0) ||
      waitpid(tid, &st, __WALL) != tid || !WIFSTOPPED(st) ||
      WSTOPSIG(st) != SIGSTOP) return fail(56);
  if (ptrace(PTRACE_ATTACH, tid, 0, 0) != -1 || errno != EPERM ||
      waitpid(tid, &st, WNOHANG) != 0) return fail(57);
  if (write(commands[1], "a", 1) != 1 || read(replies[0], &c, 1) != 1 ||
      c != 'a') return fail(58);
  if (ptrace(PTRACE_ATTACH, kid, 0, 0) || waitpid(-1, &st, __WALL) != kid ||
      !WIFSTOPPED(st)) return fail(59);
  struct user_pt_regs a, b;
  uint64_t ta, tb;
  /* Raw clone without CLONE_SETTLS inherits TLS, pthread creates its own. */
  if (read_regs(kid, &a, &ta) || read_regs(tid, &b, &tb) || (ta == tb) != spin ||
      a.sp == b.sp) return fail(60);
  struct iovec iov = {&b, sizeof(b)};
  if (ptrace(PTRACE_SETREGSET, tid, (void*)NT_PRSTATUS, &iov)) return fail(61);
  if (ptrace(PTRACE_DETACH, kid, 0, 0) || write(commands[1], "b", 1) != 1 ||
      read(replies[0], &c, 1) != 1 || c != 'b') return fail(62);
  if (spin) {
    if (ptrace(PTRACE_SETOPTIONS, tid, 0, (void*)PTRACE_O_TRACESYSGOOD) ||
        ptrace(PTRACE_SYSCALL, tid, 0, 0) || wait_stopped(tid, &st) ||
        WSTOPSIG(st) != (SIGTRAP | 0x80)) return fail(63);
    if (ptrace(PTRACE_CONT, tid, 0, 0) || waitpid(tid, &st, __WALL) != tid ||
        !WIFEXITED(st)) return fail(64);
  } else if (ptrace(PTRACE_DETACH, tid, 0, 0)) {
    return fail(65);
  }
  if (read(replies[0], &c, 1) != 1 || c != 'w' ||
      waitpid(kid, &st, 0) != kid || st) return fail(66);
  if (ptrace(PTRACE_ATTACH, tid, 0, 0) != -1 || errno != ESRCH) return fail(67);
  for (int i = 0; i < 2; ++i) {
    close(replies[i]);
    close(commands[i]);
    close(gate[i]);
  }
  return 0;
}

int main(void) {
  int rc;
  /* Safety images deny ptrace. Probe in a child so a successful TRACEME
   * cannot attach this process before the real tests run. */
  pid_t probe = fork();
  if (probe == 0) {
    errno = 0;
    if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0 && errno == EPERM) {
      _exit(2);
    }
    _exit(0);
  }
  if (probe > 0) {
    int pst = 0;
    if (waitpid(probe, &pst, 0) == probe && WIFEXITED(pst) &&
        WEXITSTATUS(pst) == 2) {
      const char denied[] = "ptrace denied\n";
      if (write(1, denied, sizeof(denied) - 1) !=
          (ssize_t)(sizeof(denied) - 1)) {
        return fail(1);
      }
      return 0;
    }
  }
  rc = test_traceme_peek_regs();
  if (rc != 0) {
    return rc;
  }
  rc = test_tracefork();
  if (rc != 0) {
    return rc;
  }
  rc = test_singlestep();
  if (rc != 0) {
    return rc;
  }
  if ((rc = test_attach(0)) || (rc = test_attach(1))) return rc;
  const char ok[] = "ptrace ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(1);
  }
  return 0;
}
