/*
 * Smoke test for AdAstra-facing syscalls: setpgid/getpgid, capget/capset,
 * prctl (securebits / CAP_AMBIENT), sched_set/getaffinity.
 *
 * Expect to run as root (e.g. sudo /bin/demo/adastra_sys_demo). Prints
 * "adastra_sys PASS" on success, or "adastra_sys FAIL N" with a step id.
 */
#include <davecc_daveos_syscalls.h>
#include <errno.h>
#include <linux/capability.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

static int fail(int code) {
  printf("adastra_sys FAIL %d errno=%d\n", code, errno);
  return code;
}

static int expect_errno(int got, int want_errno, int step) {
  if (got != -1) {
    printf("adastra_sys FAIL %d: expected -1, got %d\n", step, got);
    return step;
  }
  if (errno != want_errno) {
    printf("adastra_sys FAIL %d: errno want %d got %d\n", step, want_errno,
           errno);
    return step;
  }
  return 0;
}

/* v3 capability words: bit N lives in data[N/32], mask 1<<(N%32). */
static uint32_t* cap_word(struct __user_cap_data_struct data[2], int cap,
                          int which) {
  uint32_t* w = which == 0   ? &data[cap / 32].effective
                : which == 1 ? &data[cap / 32].permitted
                             : &data[cap / 32].inheritable;
  return w;
}

static int cap_has(struct __user_cap_data_struct data[2], int cap, int which) {
  return (*cap_word(data, cap, which) & (1u << (cap % 32))) != 0;
}

static void cap_clear(struct __user_cap_data_struct data[2], int cap,
                      int which) {
  *cap_word(data, cap, which) &= ~(1u << (cap % 32));
}

static void cap_set_bit(struct __user_cap_data_struct data[2], int cap,
                        int which) {
  *cap_word(data, cap, which) |= 1u << (cap % 32);
}

static int test_pgid(void) {
  pid_t self = getpid();
  pid_t pg = getpgid(0);
  if (pg < 0) {
    return fail(10);
  }
  printf("  getpgid(0)=%d pid=%d\n", (int)pg, (int)self);

  /* New session so we are the leader and children inherit our sid. */
  if (setsid() < 0) {
    /* Already a session leader (e.g. after getty) is fine. */
    if (errno != EPERM) {
      return fail(11);
    }
  }

  pid_t child = fork();
  if (child < 0) {
    return fail(12);
  }
  if (child == 0) {
    /* Child: wait until parent moves us into our own group. */
    for (int i = 0; i < 50; i++) {
      if (getpgid(0) == getpid()) {
        _exit(0);
      }
      (void)poll(NULL, 0, 20);
    }
    _exit(1);
  }

  /* Move child into its own process group (pgid == pid always allowed). */
  if (setpgid(child, child) != 0) {
    return fail(13);
  }
  pid_t cpg = getpgid(child);
  if (cpg != child) {
    printf("adastra_sys FAIL 14: child pgid=%d want %d\n", (int)cpg,
           (int)child);
    return 14;
  }

  /* Session leader cannot leave its group. */
  errno = 0;
  if (expect_errno(setpgid(0, 0), EPERM, 15) != 0) {
    return 15;
  }

  /* ESRCH for a bogus pid. */
  errno = 0;
  if (expect_errno(setpgid(99999, 99999), ESRCH, 16) != 0) {
    return 16;
  }
  errno = 0;
  if (expect_errno(getpgid(99999), ESRCH, 17) != 0) {
    return 17;
  }

  int st = 0;
  if (waitpid(child, &st, 0) < 0) {
    return fail(18);
  }
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    return fail(19);
  }
  printf("  setpgid/getpgid ok\n");
  return 0;
}

static int test_caps(void) {
  struct __user_cap_header_struct hdr;
  struct __user_cap_data_struct data[2];
  memset(&hdr, 0, sizeof(hdr));
  memset(data, 0, sizeof(data));

  /* Version query: null data, unknown version → kernel writes preferred. */
  hdr.version = 0;
  hdr.pid = 0;
  long q = syscall(SYS_capget, &hdr, (void*)0);
  if (q != 0 || hdr.version != _LINUX_CAPABILITY_VERSION_3) {
    printf("adastra_sys FAIL 20: query rc=%ld ver=0x%x\n", q,
           (unsigned)hdr.version);
    return 20;
  }

  hdr.version = _LINUX_CAPABILITY_VERSION_3;
  hdr.pid = 0;
  if (syscall(SYS_capget, &hdr, data) != 0) {
    return fail(21);
  }
  printf("  capget eff=0x%x%08x perm=0x%x%08x inh=0x%x%08x\n",
         data[1].effective, data[0].effective, data[1].permitted,
         data[0].permitted, data[1].inheritable, data[0].inheritable);

  /* Root should have CAP_SETUID effective. */
  if (!cap_has(data, CAP_SETUID, 0)) {
    return fail(22);
  }

  /* Drop CAP_SYSLOG from effective only (still permitted). */
  uint32_t old_eff0 = data[0].effective;
  uint32_t old_eff1 = data[1].effective;
  cap_clear(data, CAP_SYSLOG, 0);
  if (syscall(SYS_capset, &hdr, data) != 0) {
    return fail(23);
  }
  memset(data, 0, sizeof(data));
  if (syscall(SYS_capget, &hdr, data) != 0) {
    return fail(24);
  }
  if (cap_has(data, CAP_SYSLOG, 0)) {
    return fail(25);
  }
  if (!cap_has(data, CAP_SYSLOG, 1)) {
    return fail(26);
  }

  /* Raising permitted beyond current must fail with EPERM.
   * DaveOS syscall() returns -errno raw (unlike Linux glibc syscall()). */
  data[0].permitted = 0xffffffffu;
  data[1].permitted = 0xffffffffu;
  data[0].effective = old_eff0;
  data[1].effective = old_eff1;
  errno = 0;
  long bad = syscall(SYS_capset, &hdr, data);
  if (!(bad == -EPERM || (bad == -1 && errno == EPERM))) {
    printf("adastra_sys FAIL 27: raise perm rc=%ld errno=%d\n", bad, errno);
    return 27;
  }

  /* Restore full effective from permitted for later tests. */
  memset(data, 0, sizeof(data));
  if (syscall(SYS_capget, &hdr, data) != 0) {
    return fail(28);
  }
  data[0].effective = data[0].permitted;
  data[1].effective = data[1].permitted;
  if (syscall(SYS_capset, &hdr, data) != 0) {
    return fail(29);
  }
  printf("  capget/capset ok\n");
  return 0;
}

static int test_prctl(void) {
  long bits = prctl(PR_GET_SECUREBITS, 0, 0, 0, 0);
  if (bits < 0) {
    return fail(30);
  }
  printf("  securebits=%ld\n", bits);

  /* Unknown option → EINVAL. */
  errno = 0;
  if (expect_errno(prctl(9999, 0, 0, 0, 0), EINVAL, 31) != 0) {
    return 31;
  }

  /* Ambient clear / is-set. */
  if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0) {
    return fail(32);
  }
  long isset =
      prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAP_KILL, 0, 0);
  if (isset != 0) {
    return fail(33);
  }

  /* Raise needs permitted AND inheritable. Put CAP_KILL in inheritable. */
  struct __user_cap_header_struct hdr = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct data[2];
  memset(data, 0, sizeof(data));
  if (syscall(SYS_capget, &hdr, data) != 0) {
    return fail(34);
  }
  cap_set_bit(data, CAP_KILL, 2);
  if (syscall(SYS_capset, &hdr, data) != 0) {
    return fail(35);
  }
  if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_KILL, 0, 0) != 0) {
    return fail(36);
  }
  isset = prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAP_KILL, 0, 0);
  if (isset != 1) {
    return fail(37);
  }
  if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_LOWER, CAP_KILL, 0, 0) != 0) {
    return fail(38);
  }
  isset = prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAP_KILL, 0, 0);
  if (isset != 0) {
    return fail(39);
  }
  printf("  prctl ok\n");
  return 0;
}

static int test_affinity(void) {
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) != 0) {
    return fail(40);
  }
  if (!CPU_ISSET(0, &set)) {
    return fail(41);
  }
  printf("  affinity has CPU 0\n");

  CPU_ZERO(&set);
  CPU_SET(0, &set);
  if (sched_setaffinity(0, sizeof(set), &set) != 0) {
    return fail(42);
  }

  /* Empty mask (no CPU 0) → EINVAL. */
  CPU_ZERO(&set);
  errno = 0;
  if (expect_errno(sched_setaffinity(0, sizeof(set), &set), EINVAL, 43) !=
      0) {
    return 43;
  }

  /* Too-small cpusetsize → EINVAL. */
  errno = 0;
  CPU_ZERO(&set);
  CPU_SET(0, &set);
  if (expect_errno(sched_setaffinity(0, 1, &set), EINVAL, 44) != 0) {
    return 44;
  }

  errno = 0;
  if (expect_errno(sched_getaffinity(99999, sizeof(set), &set), ESRCH, 45) !=
      0) {
    return 45;
  }
  printf("  sched affinity ok\n");
  return 0;
}

int main(void) {
  printf("adastra_sys: uid=%d euid=%d\n", (int)getuid(), (int)geteuid());
  if (geteuid() != 0) {
    printf("adastra_sys FAIL 1: need euid 0 (try sudo)\n");
    return 1;
  }

  int rc;
  if ((rc = test_pgid()) != 0) {
    return rc;
  }
  if ((rc = test_caps()) != 0) {
    return rc;
  }
  if ((rc = test_prctl()) != 0) {
    return rc;
  }
  if ((rc = test_affinity()) != 0) {
    return rc;
  }

  printf("adastra_sys PASS\n");
  return 0;
}
