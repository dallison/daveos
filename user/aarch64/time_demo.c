/*
 * Smoke test: vDSO AT_SYSINFO_EHDR, clock_gettime / gettimeofday /
 * clock_settime / settimeofday, clock_getres, plus a short timerfd
 * oneshot (~2 ms).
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

  struct timespec thread_cpu, process_cpu;
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread_cpu) != 0 ||
      clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &process_cpu) != 0 ||
      process_cpu.tv_sec < thread_cpu.tv_sec ||
      (process_cpu.tv_sec == thread_cpu.tv_sec &&
       process_cpu.tv_nsec < thread_cpu.tv_nsec)) {
    return fail(21);
  }
  if (clock_getres(CLOCK_THREAD_CPUTIME_ID, &res) != 0 ||
      res.tv_sec != 0 || res.tv_nsec <= 0 ||
      clock_getres(CLOCK_PROCESS_CPUTIME_ID, NULL) != 0) {
    return fail(22);
  }
  struct timespec coarse;
  if (clock_gettime(CLOCK_MONOTONIC_COARSE, &coarse) != 0 ||
      clock_getres(CLOCK_MONOTONIC_COARSE, &res) != 0 ||
      res.tv_nsec <= 0 || coarse.tv_nsec % res.tv_nsec != 0 ||
      clock_gettime(CLOCK_REALTIME_COARSE, &coarse) != 0 ||
      clock_gettime(CLOCK_MONOTONIC_RAW, &coarse) != 0) {
    return fail(23);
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

  /* Step CLOCK_REALTIME and confirm gettimeofday sees it. */
  struct timespec set_ts;
  set_ts.tv_sec = 1700000000; /* 2023-11-14 */
  set_ts.tv_nsec = 123000000;
  if (clock_settime(CLOCK_REALTIME, &set_ts) != 0) {
    return fail(13);
  }
  struct timespec got;
  if (clock_gettime(CLOCK_REALTIME, &got) != 0) {
    return fail(14);
  }
  if (got.tv_sec < set_ts.tv_sec || got.tv_sec > set_ts.tv_sec + 1) {
    return fail(15);
  }
  struct timeval set_tv;
  set_tv.tv_sec = 1600000000; /* 2020-09-13 */
  set_tv.tv_usec = 456000;
  if (settimeofday(&set_tv, NULL) != 0) {
    return fail(16);
  }
  if (gettimeofday(&tv, NULL) != 0) {
    return fail(17);
  }
  if (tv.tv_sec < set_tv.tv_sec || tv.tv_sec > set_tv.tv_sec + 1) {
    return fail(18);
  }
  /* MONOTONIC must be unchanged by wall-clock steps. */
  if (clock_gettime(CLOCK_MONOTONIC, &mono2) != 0) {
    return fail(19);
  }
  if (mono2.tv_sec < mono1.tv_sec) {
    return fail(20);
  }

  const char ok[] = "time ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(10);
  }
  return 0;
}
