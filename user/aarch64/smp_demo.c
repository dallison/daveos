/*
 * Two CLONE_THREAD spinners. On one CPU this prints "smp: uniprocessor"
 * and exits 0 so the usual smoke run can include it. On two or more CPUs
 * each thread pins itself, and the parent checks getcpu plus user time on
 * cpu0 and cpu1 in /proc/stat.
 */
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <syscall.h>
#include <unistd.h>

#define DEMO_NR_openat 56
#define DEMO_NR_close 57
#define DEMO_NR_read 63
#define DEMO_NR_exit 93
#define DEMO_NR_nanosleep 101
#define DEMO_NR_sched_yield 124
#define DEMO_NR_sched_setaffinity 122
#define DEMO_NR_sched_getaffinity 123
#define DEMO_NR_getcpu 168
#define DEMO_NR_clone 220

#define DEMO_AT_FDCWD (-100)
#define DEMO_O_RDONLY 0

#define DEMO_CLONE_VM 0x100
#define DEMO_CLONE_FS 0x200
#define DEMO_CLONE_FILES 0x400
#define DEMO_CLONE_SIGHAND 0x800
#define DEMO_CLONE_THREAD 0x10000
#define DEMO_CLONE_SYSVSEM 0x40000
#define DEMO_THREAD_FLAGS                                              \
  (DEMO_CLONE_VM | DEMO_CLONE_FS | DEMO_CLONE_FILES | DEMO_CLONE_SIGHAND | \
   DEMO_CLONE_THREAD | DEMO_CLONE_SYSVSEM)

#define DEMO_STACK_SIZE 65536

static volatile int stop_spin = 0;
static volatile int thread_done[2];
static volatile unsigned last_cpu[2];
static volatile int saw_cpu[2];
static volatile int aff_ok[2];

static int fail(int code) {
  printf("smp FAIL %d\n", code);
  _exit(code);
  return code;
}

static void sleep_ms(long ms) {
  struct {
    long sec;
    long nsec;
  } ts;
  ts.sec = ms / 1000;
  ts.nsec = (ms % 1000) * 1000000L;
  (void)syscall(DEMO_NR_nanosleep, (long)&ts, 0L);
}

static long read_file(const char* path, char* buf, long cap) {
  long fd = syscall(DEMO_NR_openat, (long)DEMO_AT_FDCWD, (long)path,
                    (long)DEMO_O_RDONLY, 0L);
  if (fd < 0) {
    return fd;
  }
  long n = syscall(DEMO_NR_read, fd, (long)buf, cap - 1);
  (void)syscall(DEMO_NR_close, fd);
  if (n < 0) {
    return n;
  }
  buf[n] = '\0';
  return n;
}

static int count_processors(void) {
  /* One full record per CPU, including the feature strings. */
  static char buf[32 * 1024];
  long n = read_file("/proc/cpuinfo", buf, (long)sizeof(buf));
  if (n < 0) {
    return -1;
  }
  int count = 0;
  for (long i = 0; i + 10 < n; i++) {
    const char* p = buf + i;
    if (p[0] == 'p' && p[1] == 'r' && p[2] == 'o' && p[3] == 'c' &&
        p[4] == 'e' && p[5] == 's' && p[6] == 's' && p[7] == 'o' &&
        p[8] == 'r' && (p[9] == '\t' || p[9] == ' ')) {
      count++;
    }
  }
  return count;
}

/* First number on the "cpuN " line. */
static int cpu_user_ticks(const char* buf, const char* key, unsigned long* out) {
  const char* p = buf;
  while (*p != '\0') {
    const char* k = key;
    const char* s = p;
    while (*k != '\0' && *s == *k) {
      s++;
      k++;
    }
    if (*k == '\0' && *s == ' ') {
      while (*s == ' ') {
        s++;
      }
      if (*s < '0' || *s > '9') {
        return -1;
      }
      unsigned long v = 0;
      while (*s >= '0' && *s <= '9') {
        v = v * 10ul + (unsigned long)(*s - '0');
        s++;
      }
      *out = v;
      return 0;
    }
    while (*p != '\0' && *p != '\n') {
      p++;
    }
    if (*p == '\n') {
      p++;
    }
  }
  return -1;
}

static void __attribute__((noinline, noreturn)) run_cpu(int cpu) {
  unsigned long mask = 1ul << cpu;
  long rc = syscall(DEMO_NR_sched_setaffinity, 0L, (long)sizeof(mask),
                    (long)&mask);
  unsigned long got = 0;
  long grc = syscall(DEMO_NR_sched_getaffinity, 0L, (long)sizeof(got),
                     (long)&got);
  if (rc == 0 && grc >= 0 && (got & mask) != 0) {
    aff_ok[cpu] = 1;
  }
  unsigned id = 99;
  unsigned node = 0;
  /* Equal priorities are not timesliced. Yield so the parent can run
   * after nanosleep wakes it, and burn long enough for a user tick. */
  while (!stop_spin) {
    for (volatile int i = 0; i < 2000000 && !stop_spin; i++) {
    }
    if (syscall(DEMO_NR_getcpu, (long)&id, (long)&node, 0L) == 0) {
      last_cpu[cpu] = id;
      if (id == (unsigned)cpu) {
        saw_cpu[cpu] = 1;
      }
    }
    (void)syscall(DEMO_NR_sched_yield);
  }
  for (volatile int i = 0; i < 20000; i++) {
  }
  if (syscall(DEMO_NR_getcpu, (long)&id, (long)&node, 0L) == 0) {
    last_cpu[cpu] = id;
    if (id == (unsigned)cpu) {
      saw_cpu[cpu] = 1;
    }
  }
  thread_done[cpu] = 1;
  syscall(DEMO_NR_exit, 0);
  for (;;) {
  }
}

static void __attribute__((noinline, noreturn)) body0(void) { run_cpu(0); }
static void __attribute__((noinline, noreturn)) body1(void) { run_cpu(1); }

static long __attribute__((noinline)) start0(char* stack_top) {
  long r = syscall(DEMO_NR_clone, (long)DEMO_THREAD_FLAGS, (long)stack_top, 0L,
                   0L, 0L);
  if (r == 0) {
    body0();
  }
  return r;
}

static long __attribute__((noinline)) start1(char* stack_top) {
  long r = syscall(DEMO_NR_clone, (long)DEMO_THREAD_FLAGS, (long)stack_top, 0L,
                   0L, 0L);
  if (r == 0) {
    body1();
  }
  return r;
}

int main(void) {
  int ncpu = count_processors();
  if (ncpu < 0) {
    return fail(1);
  }
  if (ncpu < 2) {
    printf("smp: uniprocessor\n");
    return 0;
  }
  if (ncpu > 2) {
    /* Exercise the last affinity group as well as the two spinners. */
    unsigned long mask = 1ul << (ncpu - 1);
    if (syscall(DEMO_NR_sched_setaffinity, 0L, (long)sizeof(mask),
                (long)&mask) != 0) return fail(11);
    sleep_ms(10);
    unsigned id = 0, node = 0;
    if (syscall(DEMO_NR_getcpu, (long)&id, (long)&node, 0L) != 0 ||
        id != (unsigned)ncpu - 1) return fail(12);
    printf("smp: %d processors, running on cpu%u\n", ncpu, id);
  }

  char* s0 = mmap(NULL, DEMO_STACK_SIZE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  char* s1 = mmap(NULL, DEMO_STACK_SIZE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (s0 == MAP_FAILED || s1 == MAP_FAILED) {
    return fail(2);
  }

  if (start0(s0 + DEMO_STACK_SIZE) <= 0) {
    return fail(3);
  }
  if (start1(s1 + DEMO_STACK_SIZE) <= 0) {
    return fail(4);
  }

  sleep_ms(300);

  char statbuf[2048];
  if (read_file("/proc/stat", statbuf, (long)sizeof(statbuf)) < 0) {
    return fail(5);
  }
  unsigned long user0 = 0;
  unsigned long user1 = 0;
  if (cpu_user_ticks(statbuf, "cpu0", &user0) != 0 ||
      cpu_user_ticks(statbuf, "cpu1", &user1) != 0) {
    return fail(6);
  }

  stop_spin = 1;
  for (int i = 0; i < 50 && (thread_done[0] == 0 || thread_done[1] == 0); i++) {
    sleep_ms(10);
  }
  if (thread_done[0] == 0 || thread_done[1] == 0) {
    return fail(7);
  }
  if (aff_ok[0] == 0 || aff_ok[1] == 0) {
    return fail(8);
  }
  if (saw_cpu[0] == 0 || last_cpu[0] != 0 || saw_cpu[1] == 0 ||
      last_cpu[1] != 1) {
    return fail(9);
  }
  if (user0 == 0 || user1 == 0) {
    return fail(10);
  }

  printf("smp: ok cpu0=%lu cpu1=%lu\n", user0, user1);
  return 0;
}
