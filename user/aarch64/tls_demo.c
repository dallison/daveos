/*
 * Smoke test: static and dlopen TLS across threads for a dynamic executable.
 *
 * The main program and libtlsplug.so each have __thread data with
 * initial values. Every new thread must start from those initial values,
 * including an over-aligned variable, and must keep its own copy.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

extern int plug_tls_get(void);
extern void plug_tls_set_bss(int v);
extern int plug_tls_get_bss(void);

__thread int main_tls_init = 7;
__thread int main_tls_bss;
__thread long main_tls_wide = 9;
static __thread long main_tls_aligned __attribute__((aligned(64))) = 0x1234;

static int fail(int code) {
  char buf[32];
  int n = 0;
  buf[n++] = 't';
  buf[n++] = 'l';
  buf[n++] = 's';
  buf[n++] = ' ';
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

/* Check the initial values as seen from the current thread. */
static int check_initial(void) {
  if (main_tls_init != 7) {
    return 1;
  }
  if (main_tls_bss != 0) {
    return 2;
  }
  if (main_tls_wide != 9) {
    return 3;
  }
  if (main_tls_aligned != 0x1234) {
    return 4;
  }
  if (((uintptr_t)&main_tls_aligned % 64) != 0) {
    return 5;
  }
  if (plug_tls_get() != 42) {
    return 6;
  }
  if (plug_tls_get_bss() != 0) {
    return 7;
  }
  return 0;
}

static void* worker(void* arg) {
  (void)arg;
  int rc = check_initial();
  if (rc != 0) {
    return (void*)(intptr_t)(100 + rc);
  }
  /* Writes stay private to this thread. */
  main_tls_bss = 55;
  main_tls_init = 77;
  plug_tls_set_bss(66);
  if (main_tls_bss != 55 || plug_tls_get_bss() != 66) {
    return (void*)(intptr_t)(120);
  }
  return NULL;
}

typedef int (*Touch)(int*);
static Touch touch;
static pthread_barrier_t barrier;
static int main_log, worker_log;

static void* touch_worker(void* arg) {
  (void)arg;
  pthread_barrier_wait(&barrier);
  int result = touch(&worker_log);
  pthread_barrier_wait(&barrier);
  pthread_barrier_wait(&barrier);
  return (void*)(intptr_t)result;
}

static int check_dlopen_tls(int existing) {
  const char* path = "/lib/libtlscxx.so";
  pthread_t thread;
  main_log = worker_log = 0;
  if (pthread_barrier_init(&barrier, NULL, 2) != 0) return 60;
  if (existing && pthread_create(&thread, NULL, touch_worker, NULL)) return 61;
  void* handle = dlopen(path, RTLD_NOW);
  if (handle == NULL) return 62;
  touch = (Touch)dlsym(handle, "plug_tls_touch");
  if (touch == NULL || touch(&main_log) != 212) return 63;
  if (!existing && pthread_create(&thread, NULL, touch_worker, NULL)) return 64;
  pthread_barrier_wait(&barrier);
  pthread_barrier_wait(&barrier);
  /* The worker is outside the library but still owes both destructors.
   * Closing the last handle must not invalidate its callbacks. */
  if (existing && dlclose(handle) != 0) return 65;
  pthread_barrier_wait(&barrier);
  void* result;
  if (pthread_join(thread, &result) != 0 || (intptr_t)result != 212) return 66;
  pthread_barrier_destroy(&barrier);
  if (worker_log != 21 || main_log != 0) return 67;
  if (existing) handle = dlopen(path, RTLD_NOW);
  if (!handle || dlclose(handle) != 0 || main_log != 21) return 68;
  return 0;
}

int main(void) {
  int rc = check_initial();
  if (rc != 0) {
    return fail(10 + rc);
  }
  for (int round = 0; round < 2; round++) {
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) != 0) {
      return fail(30 + round);
    }
    void* ret = NULL;
    if (pthread_join(t, &ret) != 0) {
      return fail(32 + round);
    }
    if ((intptr_t)ret != 0) {
      return fail(40 + (int)(intptr_t)ret % 100);
    }
  }
  /* The main thread's own copies were not touched by the workers. */
  if (main_tls_bss != 0 || main_tls_init != 7 || plug_tls_get_bss() != 0) {
    return fail(50);
  }
  rc = check_dlopen_tls(1);
  if (rc == 0) rc = check_dlopen_tls(0); /* new module generation */
  if (rc != 0) return fail(rc);
  const char ok[] = "tls ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(51);
  }
  return 0;
}
