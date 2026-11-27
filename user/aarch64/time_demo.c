/*
 * Smoke test: vDSO AT_SYSINFO_EHDR, clock_gettime / gettimeofday /
 * clock_getres, plus a short timerfd oneshot (~2 ms).
 */
#include <stdint.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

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

int main(void) {
  struct timespec mono1, mono2, rt, res;
  struct timeval tv;

  if (getauxval(AT_SYSINFO_EHDR) == 0) {
    return fail(11);
  }

  if (clock_gettime(CLOCK_MONOTONIC, &mono1) != 0) {
    return fail(1);
  }
  if (clock_gettime(CLOCK_REALTIME, &rt) != 0) {
    return fail(2);
  }
  if (gettimeofday(&tv, NULL) != 0) {
    return fail(3);
  }
  /* Same clock; allow 1s boundary between the two calls. */
  if (tv.tv_sec != rt.tv_sec && tv.tv_sec != rt.tv_sec + 1 &&
      tv.tv_sec + 1 != rt.tv_sec) {
    return fail(4);
  }

  if (clock_getres(CLOCK_MONOTONIC, &res) != 0 || res.tv_sec != 0 ||
      res.tv_nsec <= 0) {
    return fail(12);
  }

  int fd = timerfd_create(CLOCK_MONOTONIC, 0);
  if (fd < 0) {
    return fail(5);
  }
  struct itimerspec its;
  memset(&its, 0, sizeof(its));
  its.it_value.tv_nsec = 2000000; /* 2 ms — below the old 10 ms tick */
  if (timerfd_settime(fd, 0, &its, NULL) != 0) {
    return fail(6);
  }
  uint64_t exp = 0;
  if (read(fd, &exp, sizeof(exp)) != (ssize_t)sizeof(exp) || exp != 1) {
    return fail(7);
  }
  (void)close(fd);

  if (clock_gettime(CLOCK_MONOTONIC, &mono2) != 0) {
    return fail(8);
  }
  int64_t dt_ns = (int64_t)(mono2.tv_sec - mono1.tv_sec) * 1000000000LL +
                  (int64_t)(mono2.tv_nsec - mono1.tv_nsec);
  /* Expect roughly >= 1 ms elapsed (timer + overhead). */
  if (dt_ns < 1000000LL) {
    return fail(9);
  }

  const char ok[] = "time ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(10);
  }
  return 0;
}
