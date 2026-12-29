/*
 * Smoke: TRACEME + PEEK/GETREGSET/CONT, TRACEFORK + GETEVENTMSG, SINGLESTEP.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/socket.h> /* struct iovec */
#include <sys/wait.h>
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
  const char ok[] = "ptrace ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(1);
  }
  return 0;
}
