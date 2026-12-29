/*
 * clone(2)/clone3(2) (TODO 111): CLONE_THREAD threads that share memory,
 * with SETTLS, PARENT_SETTID, CHILD_SETTID and CHILD_CLEARTID (joined by a
 * futex wait), Linux exit ending only the thread, and the flag combinations
 * that must be refused with EINVAL.
 *
 * The child runs the rest of clone() on its own stack: the kernel copies the
 * trap frame with x0=0 and SP=child_stack, so the child never returns from
 * clone_thread and always leaves through the Linux exit syscall.
 */
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#define DEMO_NR_clone 220
#define DEMO_NR_clone3 435
#define DEMO_NR_exit 93
#define DEMO_NR_futex 98

#define DEMO_FUTEX_WAIT_PRIVATE 128
#define DEMO_FUTEX_WAIT 0

#define DEMO_CLONE_VM 0x100
#define DEMO_CLONE_FS 0x200
#define DEMO_CLONE_FILES 0x400
#define DEMO_CLONE_SIGHAND 0x800
#define DEMO_CLONE_VFORK 0x4000
#define DEMO_CLONE_THREAD 0x10000
#define DEMO_CLONE_SYSVSEM 0x40000
#define DEMO_CLONE_SETTLS 0x80000
#define DEMO_CLONE_PARENT_SETTID 0x100000
#define DEMO_CLONE_CHILD_CLEARTID 0x200000
#define DEMO_CLONE_CHILD_SETTID 0x1000000

#define DEMO_EINVAL 22
#define DEMO_STACK_SIZE 65536
#define DEMO_THREAD_FLAGS                                                    \
  (DEMO_CLONE_VM | DEMO_CLONE_FS | DEMO_CLONE_FILES | DEMO_CLONE_SIGHAND |   \
   DEMO_CLONE_THREAD | DEMO_CLONE_SYSVSEM)

/* Set by the threads; read by the parent after the join. */
static volatile int shared_value = 0;
static volatile uint64_t child_tp = 0;
static volatile int32_t ptid = -1;  /* CLONE_PARENT_SETTID */
static volatile int32_t ctid = 1;   /* CLONE_CHILD_CLEARTID, zeroed at exit */
static volatile int32_t cset = -1;  /* CLONE_CHILD_SETTID */
static volatile int32_t ctid3 = 1;  /* clone3 CLEARTID */
static volatile int shared3 = 0;

static int fail(int code) {
  printf("clone FAIL %d\n", code);
  _exit(code);
  return code;
}

static volatile int got_clone_usr1;
static int clone_mark;

static void on_clone_usr1(int sig) {
  (void)sig;
  got_clone_usr1 = 1;
}

static int clone_entry(void* arg) {
  *(int*)arg = 42;
  return 3;
}

static uint64_t read_tp(void) {
  uint64_t v;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
  return v;
}

static long futex_wait(volatile int32_t* word, int32_t expected) {
  struct {
    long sec;
    long nsec;
  } ts = {0, 10000000};
  return syscall(DEMO_NR_futex, (long)word, DEMO_FUTEX_WAIT_PRIVATE,
                 (long)expected, (long)&ts, 0L, 0L);
}

/* Wait (bounded) until the kernel clears |word| on the thread's exit. */
static int join_cleared(volatile int32_t* word) {
  for (int i = 0; i < 500 && *word != 0; i++) {
    (void)futex_wait(word, 1);
  }
  return *word == 0 ? 0 : -1;
}

/* Thread body: runs on the new stack, never returns. */
static void __attribute__((noinline, noreturn)) thread_body(void) {
  shared_value = 42;
  child_tp = read_tp();
  syscall(DEMO_NR_exit, 0);
  for (;;) {
  }
}

/* clone(CLONE_THREAD) through the legacy entry; the child takes thread_body. */
static long clone_thread(char* stack_top, uint64_t tls) {
  long flags = DEMO_THREAD_FLAGS | DEMO_CLONE_SETTLS |
               DEMO_CLONE_PARENT_SETTID | DEMO_CLONE_CHILD_CLEARTID;
  long r = syscall(DEMO_NR_clone, flags, (long)stack_top, (long)&ptid,
                   (long)tls, (long)&ctid);
  if (r == 0) {
    thread_body();
  }
  return r;
}

static void __attribute__((noinline, noreturn)) thread3_body(void) {
  shared3 = 7;
  syscall(DEMO_NR_exit, 0);
  for (;;) {
  }
}

int main(void) {
  char* stack = mmap(NULL, DEMO_STACK_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED) {
    return fail(1);
  }
  char* stack_top = stack + DEMO_STACK_SIZE;

  /* Refusals: VM without THREAD (no vfork), THREAD without FS/FILES/SIGHAND,
   * and a null CHILD_SETTID pointer. */
  if (syscall(DEMO_NR_clone, DEMO_CLONE_VM, (long)stack_top, 0L, 0L, 0L) !=
      -EINVAL) {
    return fail(2);
  }
  if (syscall(DEMO_NR_clone, DEMO_CLONE_VM | DEMO_CLONE_THREAD,
              (long)stack_top, 0L, 0L, 0L) != -EINVAL) {
    return fail(3);
  }
  if (syscall(DEMO_NR_clone, DEMO_CLONE_CHILD_SETTID, 0L, 0L, 0L, 0L) !=
      -EINVAL) {
    return fail(4);
  }

  /* Thread with SETTLS: its TLS pointer is the one passed in, and the tid
   * is written to the parent word before the child runs. */
  uint64_t tls_value = 0x5a5a0000ull;
  long tid = clone_thread(stack_top, tls_value);
  if (tid <= 0) {
    return fail(5);
  }
  if (ptid != (int32_t)tid) {
    return fail(6);
  }
  if (join_cleared(&ctid) != 0) {
    return fail(7);
  }
  if (shared_value != 42) {
    return fail(8);
  }
  if (child_tp != tls_value) {
    return fail(9);
  }

  /* CHILD_SETTID: the word holds the tid as soon as clone returns. */
  char* stack2 = mmap(NULL, DEMO_STACK_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack2 == MAP_FAILED) {
    return fail(10);
  }
  long flags = DEMO_THREAD_FLAGS | DEMO_CLONE_CHILD_SETTID;
  long settid_tid = syscall(DEMO_NR_clone, flags, (long)(stack2 + DEMO_STACK_SIZE),
                            0L, 0L, (long)&cset);
  if (settid_tid == 0) {
    thread_body(); /* child: same exit path as the other threads */
  }
  if (settid_tid <= 0) {
    return fail(12);
  }
  if (cset != (int32_t)settid_tid) {
    return fail(11);
  }

  /* clone3 with a stack, CLEARTID and no TLS change. */
  char* stack3 = mmap(NULL, DEMO_STACK_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack3 == MAP_FAILED) {
    return fail(13);
  }
  uint64_t args[8] = {0};
  args[0] = DEMO_THREAD_FLAGS | DEMO_CLONE_CHILD_CLEARTID; /* flags */
  args[2] = (uint64_t)(uintptr_t)&ctid3;                   /* child_tid */
  args[5] = (uint64_t)(uintptr_t)stack3;                   /* stack */
  args[6] = DEMO_STACK_SIZE;                               /* stack_size */
  ctid3 = 1;
  long tid3 = syscall(DEMO_NR_clone3, (long)args, 64L, 0L, 0L, 0L, 0L);
  if (tid3 == 0) {
    thread3_body();
  }
  if (tid3 <= 0) {
    return fail(14);
  }
  if (join_cleared(&ctid3) != 0 || shared3 != 7) {
    return fail(15);
  }

  /* clone3 refusals: too small, and a non-zero exit signal with THREAD. */
  if (syscall(DEMO_NR_clone3, (long)args, 40L, 0L, 0L, 0L, 0L) !=
      -EINVAL) {
    return fail(16);
  }
  args[4] = 17; /* SIGCHLD-style exit_signal */
  if (syscall(DEMO_NR_clone3, (long)args, 64L, 0L, 0L, 0L, 0L) !=
      -EINVAL) {
    return fail(17);
  }

  /* Process clone: CHILD_SETTID / CLEARTID on a shared word, and the low
   * byte is the death signal (SIGUSR1, not SIGCHLD). */
  int32_t* shared_tid = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (shared_tid == MAP_FAILED) {
    return fail(18);
  }
  *shared_tid = 1;
  if (signal(SIGUSR1, on_clone_usr1) == SIG_ERR) {
    return fail(19);
  }
  got_clone_usr1 = 0;
  long proc = syscall(DEMO_NR_clone,
                      (long)(DEMO_CLONE_CHILD_SETTID |
                             DEMO_CLONE_CHILD_CLEARTID | 10),
                      0L, 0L, 0L, (long)shared_tid);
  if (proc == 0) {
    if (*shared_tid != (int32_t)getpid()) {
      _exit(20);
    }
    _exit(0);
  }
  if (proc < 0) {
    return fail(21);
  }
  int status = 1;
  for (;;) {
    pid_t waited = waitpid((pid_t)proc, &status, 0);
    if (waited == (pid_t)proc) {
      break;
    }
    if (waited < 0 && errno == EINTR) {
      continue;
    }
    return fail(22);
  }
  if (status != 0 || *shared_tid != 0 || !got_clone_usr1) {
    printf("clone exit: status=%d tid=%d SIGUSR1=%d\n", status, *shared_tid, got_clone_usr1);
    return fail(23);
  }

  /* libc clone() runs a function on the child stack and exits the thread. */
  clone_mark = 0;
  char* cstack = mmap(NULL, DEMO_STACK_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (cstack == MAP_FAILED) {
    return fail(24);
  }
  ctid = 1;
  long spawned = syscall(DEMO_NR_clone,
                         DEMO_THREAD_FLAGS | DEMO_CLONE_CHILD_CLEARTID,
                         (long)(cstack + DEMO_STACK_SIZE), 0L, 0L, (long)&ctid);
  if (spawned == 0) {
    clone_mark = 42;
    syscall(DEMO_NR_exit, 0);
    for (;;) {
    }
  }
  if (spawned <= 0) {
    return fail(25);
  }
  for (int i = 0; i < 1000000 && clone_mark != 42; i++) {
    sched_yield();
  }
  if (clone_mark != 42) {
    return fail(26);
  }
  if (join_cleared(&ctid) != 0) {
    return fail(27);
  }

  /* The process is still here after every thread exit. */
  printf("clone ok\n");
  return 0;
}
