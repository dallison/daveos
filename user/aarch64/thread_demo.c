/*
 * Smoke test for in-process threads + pthreads on DaveOS.
 */
#include <davecc_daveos_syscalls.h>
#include <pthread.h>
#include <stdint.h>
#include <threads.h>
#include <unistd.h>

static volatile int g_flag;
static mtx_t g_mtx;
static cnd_t g_cnd;

static int worker(void* arg) {
  int* out = (int*)arg;
  *out = 42;
  mtx_lock(&g_mtx);
  g_flag = 1;
  cnd_signal(&g_cnd);
  mtx_unlock(&g_mtx);
  return 7;
}

static void* pthread_worker(void* arg) {
  return (void*)(intptr_t)((int)(intptr_t)arg + 1);
}

static int fail(int code) {
  char buf[32];
  int n = 0;
  buf[n++] = 'f';
  buf[n++] = 'a';
  buf[n++] = 'i';
  buf[n++] = 'l';
  buf[n++] = ' ';
  if (code >= 100) {
    buf[n++] = (char)('0' + (code / 100) % 10);
  }
  if (code >= 10) {
    buf[n++] = (char)('0' + (code / 10) % 10);
  }
  buf[n++] = (char)('0' + code % 10);
  buf[n++] = '\n';
  (void)write(1, buf, (size_t)n);
  return code;
}

int main(void) {
  if (mtx_init(&g_mtx, mtx_plain) != thrd_success ||
      cnd_init(&g_cnd) != thrd_success) {
    return fail(1);
  }

  int slot = 0;
  thrd_t t = 0;
  if (thrd_create(&t, worker, &slot) != thrd_success || t == 0) {
    return fail(2);
  }

  mtx_lock(&g_mtx);
  while (g_flag == 0) {
    if (cnd_wait(&g_cnd, &g_mtx) != thrd_success) {
      mtx_unlock(&g_mtx);
      return fail(3);
    }
  }
  mtx_unlock(&g_mtx);

  int res = 0;
  if (thrd_join(t, &res) != thrd_success || res != 7 || slot != 42) {
    return fail(4);
  }

  pthread_t pt = 0;
  if (pthread_create(&pt, NULL, pthread_worker, (void*)(intptr_t)99) != 0) {
    return fail(5);
  }
  void* pv = NULL;
  if (pthread_join(pt, &pv) != 0 || (intptr_t)pv != 100) {
    return fail(6);
  }

  if (thrd_current() == 0) {
    return fail(7);
  }

  const char ok[] = "threads ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(8);
  }
  return 0;
}
