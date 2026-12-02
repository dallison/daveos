/*
 * Smoke test: static TLS across threads for a dynamic executable.
 *
 * The main program and libtlsplug.so each have __thread data with
 * initial values. Every new thread must start from those initial values,
 * including an over-aligned variable, and must keep its own copy.
 */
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
  const char ok[] = "tls ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(51);
  }
  return 0;
}
