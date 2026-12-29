/*
 * futex(2) (TODO 111): FUTEX_WAIT / FUTEX_WAKE across threads of one process.
 * Covers EAGAIN on a mismatched word, zero and expiring timeouts, EINVAL,
 * EFAULT, ENOSYS, waking one waiter and waking all waiters.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <syscall.h>
#include <time.h>
#include <unistd.h>

#define DEMO_FUTEX_WAIT 0
#define DEMO_FUTEX_WAKE 1
#define DEMO_FUTEX_WAIT_BITSET 9
#define DEMO_FUTEX_WAKE_BITSET 10
#define DEMO_FUTEX_PRIVATE 128
#define DEMO_FUTEX_CLOCK_REALTIME 256
#define DEMO_FUTEX_LOCK_PI 6 /* not supported: must be ENOSYS */

#ifndef SYS_futex
#define SYS_futex 98
#endif

struct waiter_arg {
  uint32_t* word;
  long rc;
};

static uint32_t w0 = 0;
static uint32_t w1 = 0;
static uint32_t w2 = 0;
/* Never woken: a timed FUTEX_WAIT on it is the demo's pause (no nanosleep). */
static uint32_t nap_word = 0;

static long futex(void* addr, long op, long val, void* timeout) {
  return syscall(SYS_futex, (long)addr, op, val, (long)timeout, 0L, 0L);
}

static int fail(int code) {
  printf("futex FAIL %d\n", code);
  _exit(code);
  return code;
}

static void* waiter(void* arg) {
  struct waiter_arg* w = arg;
  w->rc = futex(w->word, DEMO_FUTEX_WAIT | DEMO_FUTEX_PRIVATE, 0, NULL);
  return NULL;
}

static void* bitset_waiter(void* arg) {
  struct waiter_arg* w = arg;
  w->rc = syscall(SYS_futex, w->word, DEMO_FUTEX_WAIT_BITSET |
                  DEMO_FUTEX_PRIVATE | DEMO_FUTEX_CLOCK_REALTIME,
                  0L, NULL, 0L, 2L);
  return NULL;
}

/* Pause about one tick: a timed FUTEX_WAIT that nothing wakes. */
static void nap(void) {
  struct timespec t = {0, 1000000};
  futex(&nap_word, DEMO_FUTEX_WAIT | DEMO_FUTEX_PRIVATE, 0, &t);
}

/* Wake until |want| waiters are woken; each wake is a count of parked waiters. */
static int wake_until(uint32_t* word, long want) {
  long total = 0;
  for (int i = 0; i < 500 && total < want; i++) {
    long n = futex(word, DEMO_FUTEX_WAKE | DEMO_FUTEX_PRIVATE, INT32_MAX, NULL);
    if (n < 0) {
      return -1;
    }
    total += n;
    if (total < want) {
      nap();
    }
  }
  return total == want ? 0 : -1;
}

int main(void) {
  /* Mismatched word: EAGAIN. */
  if (futex(&w0, DEMO_FUTEX_WAIT | DEMO_FUTEX_PRIVATE, 1, NULL) !=
      -EAGAIN) {
    return fail(1);
  }
  /* Matching word, zero timeout: ETIMEDOUT at once. */
  struct timespec zero = {0, 0};
  if (futex(&w0, DEMO_FUTEX_WAIT | DEMO_FUTEX_PRIVATE, 0, &zero) !=
      -ETIMEDOUT) {
    return fail(2);
  }
  /* Matching word, 20 ms timeout: ETIMEDOUT after the sleep. */
  struct timespec ms20 = {0, 20000000};
  if (futex(&w0, DEMO_FUTEX_WAIT | DEMO_FUTEX_PRIVATE, 0, &ms20) !=
      -ETIMEDOUT) {
    return fail(3);
  }
  /* Wake with no waiters: 0 woken. */
  if (futex(&w0, DEMO_FUTEX_WAKE | DEMO_FUTEX_PRIVATE, 1, NULL) != 0) {
    return fail(4);
  }
  /* Unaligned word: EINVAL. Bad pointer: EFAULT. Unsupported op: ENOSYS. */
  if (futex((char*)&w0 + 1, DEMO_FUTEX_WAIT, 0, NULL) != -EINVAL) {
    return fail(5);
  }
  if (syscall(SYS_futex, (long)0x10, DEMO_FUTEX_WAIT, 0L, 0L, 0L, 0L) !=
      -EFAULT) {
    return fail(6);
  }
  if (futex(&w0, DEMO_FUTEX_LOCK_PI, 0, NULL) != -ENOSYS) {
    return fail(7);
  }

  /* One waiter parked on w1; wake exactly one. */
  struct waiter_arg one = {&w1, -1};
  pthread_t t1;
  if (pthread_create(&t1, NULL, waiter, &one) != 0) {
    return fail(8);
  }
  if (wake_until(&w1, 1) != 0) {
    return fail(9);
  }
  pthread_join(t1, NULL);
  if (one.rc != 0) {
    return fail(10);
  }

  /* Two waiters parked on w2; one wake-all releases both. */
  struct waiter_arg two_a = {&w2, -1};
  struct waiter_arg two_b = {&w2, -1};
  pthread_t ta;
  pthread_t tb;
  if (pthread_create(&ta, NULL, waiter, &two_a) != 0 ||
      pthread_create(&tb, NULL, waiter, &two_b) != 0) {
    return fail(11);
  }
  if (wake_until(&w2, 2) != 0) {
    return fail(12);
  }
  pthread_join(ta, NULL);
  pthread_join(tb, NULL);
  if (two_a.rc != 0 || two_b.rc != 0) {
    return fail(13);
  }

  struct timespec past;
  if (clock_gettime(CLOCK_REALTIME, &past) ||
      syscall(SYS_futex, &w0, DEMO_FUTEX_WAIT_BITSET | DEMO_FUTEX_CLOCK_REALTIME,
              0L, &past, 0L, 1L) != -ETIMEDOUT ||
      syscall(SYS_futex, &w0, DEMO_FUTEX_WAIT_BITSET, 1L, &zero, 0L, 1L) != -EAGAIN ||
      syscall(SYS_futex, &w0, DEMO_FUTEX_WAIT_BITSET, 0L, NULL, 0L, 0L) != -EINVAL) {
    return fail(14);
  }
  struct waiter_arg masked = {&w0, -1};
  if (pthread_create(&t1, NULL, bitset_waiter, &masked) != 0) {
    return fail(15);
  }
  const int wake = DEMO_FUTEX_WAKE_BITSET | DEMO_FUTEX_PRIVATE;
  long n = 0;
  for (int i = 0; i < 100 && n == 0; ++i) {
    nap();
    if (syscall(SYS_futex, &w0, wake, 1L, NULL, 0L, 1L) != 0) {
      return fail(16);
    }
    n = syscall(SYS_futex, &w0, wake, 1L, NULL, 0L, 2L);
  }
  if (n != 1 || pthread_join(t1, NULL) != 0 || masked.rc != 0) {
    return fail(17);
  }

  printf("futex ok\n");
  return 0;
}
