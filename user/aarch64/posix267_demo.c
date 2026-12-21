/*
 * POSIX.1b smoke: clock_nanosleep, timer_getoverrun, sched_* realtime
 * queries, O_SYNC, aio_fsync, aio/lio notification, and aio_cancel.
 */
#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int aio_sig;
static volatile int lio_sig;
static volatile int cancel_sig;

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

static void on_aio(int sig) {
  (void)sig;
  aio_sig = 1;
}

static void on_lio(int sig) {
  (void)sig;
  lio_sig = 1;
}

static void on_cancel(int sig) {
  (void)sig;
  cancel_sig = 1;
}

static int wait_flag(volatile int* flag) {
  int i;
  for (i = 0; i < 50; i++) {
    struct timespec slice;
    if (*flag) {
      return 0;
    }
    slice.tv_sec = 0;
    slice.tv_nsec = 10000000L;
    (void)nanosleep(&slice, NULL);
  }
  return *flag ? 0 : -1;
}

int main(void) {
  struct timespec req, rem, now, iv;
  struct sched_param sp, got;
  struct sigevent sev;
  struct itimerspec its;
  struct sigaction sa;
  struct aiocb cb, wcb, ccb[8];
  const struct aiocb* list[1];
  struct aiocb* lio[1];
  sigset_t block, old;
  timer_t tid;
  char buf[8];
  char wbuf[8];
  int fd;
  int rc;
  int fl;
  int i;
  int canceled;

  req.tv_sec = 0;
  req.tv_nsec = 20000000L;
  rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &rem);
  if (rc != 0) {
    return fail(1);
  }
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
    return fail(2);
  }
  req = now;
  req.tv_nsec += 20000000L;
  if (req.tv_nsec >= 1000000000L) {
    req.tv_sec++;
    req.tv_nsec -= 1000000000L;
  }
  rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &req, NULL);
  if (rc != 0) {
    return fail(3);
  }

  if (sched_get_priority_min(SCHED_FIFO) != 1 ||
      sched_get_priority_max(SCHED_RR) != 99 ||
      sched_get_priority_min(SCHED_OTHER) != 0 ||
      sched_get_priority_max(SCHED_OTHER) != 0) {
    return fail(4);
  }
  if (sched_rr_get_interval(0, &iv) != 0) {
    return fail(5);
  }
  if (iv.tv_sec == 0 && iv.tv_nsec == 0) {
    return fail(6);
  }
  sp.sched_priority = 10;
  if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
    return fail(7);
  }
  sp.sched_priority = 20;
  if (sched_setparam(0, &sp) != 0) {
    return fail(8);
  }
  if (sched_getparam(0, &got) != 0 || got.sched_priority != 20) {
    return fail(9);
  }
  sp.sched_priority = 0;
  if (sched_setscheduler(0, SCHED_OTHER, &sp) != 0) {
    return fail(10);
  }

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_aio;
  if (sigaction(SIGUSR1, &sa, NULL) != 0) {
    return fail(11);
  }
  sa.sa_handler = on_lio;
  if (sigaction(SIGUSR2, &sa, NULL) != 0) {
    return fail(12);
  }

  /* Block so expirations stay pending and timer_getoverrun can count them.
   * SIG_IGN would drop the signal, so the pending bit would never stick. */
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_aio;
  if (sigaction(SIGRTMIN, &sa, NULL) != 0) {
    return fail(13);
  }
  sigemptyset(&block);
  sigaddset(&block, SIGRTMIN);
  if (sigprocmask(SIG_BLOCK, &block, &old) != 0) {
    return fail(13);
  }
  memset(&sev, 0, sizeof(sev));
  sev.sigev_notify = SIGEV_SIGNAL;
  sev.sigev_signo = SIGRTMIN;
  if (timer_create(CLOCK_MONOTONIC, &sev, &tid) != 0) {
    return fail(14);
  }
  memset(&its, 0, sizeof(its));
  its.it_value.tv_nsec = 1000000L;
  its.it_interval.tv_nsec = 1000000L;
  if (timer_settime(tid, 0, &its, NULL) != 0) {
    return fail(15);
  }
  req.tv_sec = 0;
  req.tv_nsec = 50000000L;
  if (nanosleep(&req, NULL) != 0) {
    return fail(16);
  }
  if (timer_getoverrun(tid) < 1) {
    return fail(17);
  }
  if (timer_delete(tid) != 0) {
    return fail(18);
  }
  sa.sa_handler = SIG_IGN;
  if (sigaction(SIGRTMIN, &sa, NULL) != 0) {
    return fail(19);
  }
  if (sigprocmask(SIG_SETMASK, &old, NULL) != 0) {
    return fail(19);
  }

  fd = open("/tmp/p267", O_RDWR | O_CREAT | O_TRUNC | O_SYNC, 0644);
  if (fd < 0) {
    return fail(20);
  }
  fl = fcntl(fd, F_GETFL);
  if (fl < 0 || (fl & O_SYNC) != O_SYNC) {
    close(fd);
    return fail(21);
  }
  if (write(fd, "sync", 4) != 4) {
    close(fd);
    return fail(22);
  }
  if (pread(fd, buf, 4, 0) != 4 || memcmp(buf, "sync", 4) != 0) {
    close(fd);
    return fail(23);
  }
  if (fcntl(fd, F_SETFL, (fl & ~O_SYNC) | O_DSYNC) != 0) {
    close(fd);
    return fail(24);
  }
  fl = fcntl(fd, F_GETFL);
  if (fl < 0 || (fl & O_DSYNC) == 0) {
    close(fd);
    return fail(25);
  }
  if (pwrite(fd, "dsyn", 4, 0) != 4) {
    close(fd);
    return fail(26);
  }

  memset(&cb, 0, sizeof(cb));
  cb.aio_fildes = fd;
  cb.aio_reqprio = 0;
  if (aio_fsync(O_SYNC, &cb) != 0) {
    close(fd);
    return fail(27);
  }
  list[0] = &cb;
  req.tv_sec = 1;
  req.tv_nsec = 0;
  if (aio_suspend(list, 1, &req) != 0) {
    close(fd);
    return fail(28);
  }
  if (aio_error(&cb) != 0 || aio_return(&cb) != 0) {
    close(fd);
    return fail(29);
  }

  memcpy(wbuf, "aio!", 4);
  memset(&wcb, 0, sizeof(wcb));
  wcb.aio_fildes = fd;
  wcb.aio_buf = wbuf;
  wcb.aio_nbytes = 4;
  wcb.aio_offset = 0;
  wcb.aio_reqprio = 1;
  wcb.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
  wcb.aio_sigevent.sigev_signo = SIGUSR1;
  aio_sig = 0;
  if (aio_write(&wcb) != 0) {
    close(fd);
    return fail(30);
  }
  list[0] = &wcb;
  if (aio_suspend(list, 1, &req) != 0) {
    close(fd);
    return fail(31);
  }
  if (aio_error(&wcb) != 0 || aio_return(&wcb) != 4) {
    close(fd);
    return fail(32);
  }
  if (wait_flag(&aio_sig) != 0) {
    close(fd);
    return fail(33);
  }

  memset(&cb, 0, sizeof(cb));
  cb.aio_fildes = fd;
  cb.aio_buf = buf;
  cb.aio_nbytes = 4;
  cb.aio_offset = 0;
  cb.aio_lio_opcode = LIO_READ;
  lio[0] = &cb;
  memset(&sev, 0, sizeof(sev));
  sev.sigev_notify = SIGEV_SIGNAL;
  sev.sigev_signo = SIGUSR2;
  lio_sig = 0;
  if (lio_listio(LIO_NOWAIT, lio, 1, &sev) != 0) {
    close(fd);
    return fail(34);
  }
  list[0] = &cb;
  if (aio_suspend(list, 1, &req) != 0) {
    close(fd);
    return fail(35);
  }
  if (aio_error(&cb) != 0 || aio_return(&cb) != 4 || memcmp(buf, "aio!", 4) != 0) {
    close(fd);
    return fail(36);
  }
  if (wait_flag(&lio_sig) != 0) {
    close(fd);
    return fail(37);
  }

  sa.sa_handler = on_cancel;
  if (sigaction(SIGUSR1, &sa, NULL) != 0) {
    close(fd);
    return fail(38);
  }
  canceled = 0;
  cancel_sig = 0;
  for (i = 0; i < 8; i++) {
    memset(&ccb[i], 0, sizeof(ccb[i]));
    ccb[i].aio_fildes = fd;
    ccb[i].aio_buf = wbuf;
    ccb[i].aio_nbytes = 4;
    ccb[i].aio_offset = 0;
    ccb[i].aio_reqprio = i;
    ccb[i].aio_sigevent.sigev_notify = SIGEV_SIGNAL;
    ccb[i].aio_sigevent.sigev_signo = SIGUSR1;
    if (aio_write(&ccb[i]) != 0) {
      break;
    }
  }
  for (; i > 0; i--) {
    rc = aio_cancel(fd, &ccb[i - 1]);
    if (rc == AIO_CANCELED) {
      canceled++;
      list[0] = &ccb[i - 1];
      (void)aio_suspend(list, 1, &req);
      if (aio_error(&ccb[i - 1]) != ECANCELED) {
        close(fd);
        return fail(39);
      }
      (void)aio_return(&ccb[i - 1]);
    } else if (rc == AIO_ALLDONE || rc == AIO_NOTCANCELED) {
      list[0] = &ccb[i - 1];
      (void)aio_suspend(list, 1, &req);
      (void)aio_return(&ccb[i - 1]);
    } else {
      close(fd);
      return fail(40);
    }
  }
  if (canceled > 0 && wait_flag(&cancel_sig) != 0) {
    close(fd);
    return fail(41);
  }

  close(fd);
  unlink("/tmp/p267");
  (void)write(1, "POSIX267_OK\n", 12);
  return 0;
}
