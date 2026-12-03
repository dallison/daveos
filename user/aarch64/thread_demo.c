/*
 * Smoke test for in-process threads + pthreads on DaveOS.
 */
#include <davecc_daveos_syscalls.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/mman.h>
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

static volatile int g_hold;
static volatile int g_started;

static void* hold_worker(void* arg) {
  (void)arg;
  g_started = 1;
  while (g_hold == 0) {
    thrd_yield();
  }
  return NULL;
}

struct StackProbe {
  unsigned long long lo;
  unsigned long long hi;
  unsigned long long sp;
  int ok;
};

static void* stack_probe(void* arg) {
  struct StackProbe* probe = (struct StackProbe*)arg;
  unsigned long long sp = 0;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  probe->sp = sp;
  probe->ok = (sp >= probe->lo && sp < probe->hi) ? 1 : 0;
  return (void*)(intptr_t)probe->ok;
}

struct MapSpan {
  unsigned long long start;
  unsigned long long end;
  char perms[5];
};

static int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static int parse_hex(const char** ps, unsigned long long* out) {
  const char* s = *ps;
  unsigned long long value = 0;
  int digits = 0;
  for (;;) {
    int digit = hex_nibble(*s);
    if (digit < 0) break;
    value = (value << 4) | (unsigned)digit;
    s++;
    digits++;
  }
  if (digits == 0) return 0;
  *out = value;
  *ps = s;
  return 1;
}

static int parse_map(const char* s, struct MapSpan* span) {
  if (!parse_hex(&s, &span->start) || *s != '-') return 0;
  s++;
  if (!parse_hex(&s, &span->end) || *s != ' ') return 0;
  s++;
  for (int i = 0; i < 4; i++) {
    if (*s == '\0') return 0;
    span->perms[i] = *s++;
  }
  span->perms[4] = '\0';
  return 1;
}

/* A PROT_NONE region of |guard| bytes immediately followed by a writable
 * region of |stack| bytes. */
static int maps_have_guard(unsigned long long guard, unsigned long long stack) {
  int fd = open("/proc/self/maps", O_RDONLY);
  if (fd < 0) return 0;
  char buf[8192];
  /* procfs generates maps into an 8 KiB buffer, so this read matches it. */
  int used = 0;
  while (used < (int)sizeof(buf) - 1) {
    ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - (size_t)used);
    if (n <= 0) break;
    used += (int)n;
  }
  close(fd);
  buf[used] = '\0';
  struct MapSpan prev;
  int have_prev = 0;
  char* line = buf;
  while (*line != '\0') {
    char* nl = line;
    while (*nl != '\0' && *nl != '\n') nl++;
    char saved = *nl;
    *nl = '\0';
    struct MapSpan span;
    if (parse_map(line, &span)) {
      if (have_prev && prev.end == span.start &&
          prev.end - prev.start == guard && span.end - span.start == stack &&
          prev.perms[0] == '-' && prev.perms[1] == '-' && prev.perms[2] == '-' &&
          span.perms[0] == 'r' && span.perms[1] == 'w') {
        return 1;
      }
      prev = span;
      have_prev = 1;
    }
    if (saved == '\0') break;
    line = nl + 1;
  }
  return 0;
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

  pthread_attr_t attr;
  int state = 0;
  size_t stack_size = 0;
  size_t guard_size = 0;
  void* stack_addr = (void*)1;
  if (pthread_attr_init(NULL) != EINVAL ||
      pthread_attr_init(&attr) != 0 ||
      pthread_attr_getdetachstate(&attr, &state) != 0 ||
      state != PTHREAD_CREATE_JOINABLE ||
      pthread_attr_getstacksize(&attr, &stack_size) != 0 ||
      stack_size != 256u * 1024u ||
      pthread_attr_getguardsize(&attr, &guard_size) != 0 ||
      guard_size != 4096u ||
      pthread_attr_getstack(&attr, &stack_addr, &stack_size) != 0 ||
      stack_addr != NULL) {
    return fail(9);
  }
  if (pthread_attr_setstacksize(&attr, 1000) != EINVAL ||
      pthread_attr_getstacksize(&attr, &stack_size) != 0 ||
      stack_size != 256u * 1024u ||
      pthread_attr_setdetachstate(&attr, 99) != EINVAL ||
      pthread_attr_setstack(&attr, NULL, 64u * 1024u) != EINVAL) {
    return fail(10);
  }
  if (pthread_attr_destroy(&attr) != 0 ||
      pthread_attr_getdetachstate(&attr, &state) != EINVAL) {
    return fail(11);
  }

  /* 64 KiB stack over an 8 KiB guard, visible in /proc/self/maps while the
   * thread is alive and gone after join. */
  if (pthread_attr_init(&attr) != 0 ||
      pthread_attr_setstacksize(&attr, 64u * 1024u) != 0 ||
      pthread_attr_setguardsize(&attr, 8192u) != 0) {
    return fail(12);
  }
  g_hold = 0;
  g_started = 0;
  if (pthread_create(&pt, &attr, hold_worker, NULL) != 0) {
    return fail(13);
  }
  while (g_started == 0) {
    thrd_yield();
  }
  if (!maps_have_guard(8192, 64u * 1024u)) {
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd >= 0) {
      char maps[8192];
      ssize_t n = read(fd, maps, sizeof(maps));
      close(fd);
      if (n > 0) {
        (void)write(1, maps, (size_t)n);
      }
    }
    g_hold = 1;
    pthread_join(pt, NULL);
    return fail(14);
  }
  g_hold = 1;
  if (pthread_join(pt, NULL) != 0) {
    return fail(15);
  }
  if (maps_have_guard(8192, 64u * 1024u)) {
    return fail(16);
  }

  /* Caller-owned stack: the thread runs there, and join does not unmap it. */
  const size_t user_stack = 64u * 1024u;
  void* mem = mmap(NULL, user_stack, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) {
    return fail(17);
  }
  struct StackProbe probe;
  probe.lo = (unsigned long long)(uintptr_t)mem;
  probe.hi = probe.lo + user_stack;
  probe.sp = 0;
  probe.ok = 0;
  if (pthread_attr_setstack(&attr, mem, user_stack) != 0 ||
      pthread_attr_setguardsize(&attr, 16384u) != 0 ||
      pthread_create(&pt, &attr, stack_probe, &probe) != 0) {
    return fail(18);
  }
  void* probe_ret = NULL;
  if (pthread_join(pt, &probe_ret) != 0 || (intptr_t)probe_ret != 1 ||
      probe.ok != 1) {
    return fail(19);
  }
  ((volatile char*)mem)[0] = 1;
  if (munmap(mem, user_stack) != 0) {
    return fail(20);
  }

  /* Detached at create: join while it is still alive is EINVAL. */
  g_hold = 0;
  g_started = 0;
  if (pthread_attr_init(&attr) != 0 ||
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0 ||
      pthread_create(&pt, &attr, hold_worker, NULL) != 0) {
    return fail(21);
  }
  while (g_started == 0) {
    thrd_yield();
  }
  if (pthread_join(pt, NULL) != EINVAL) {
    g_hold = 1;
    return fail(22);
  }
  if (pthread_detach(pt) != EINVAL) {
    g_hold = 1;
    return fail(23);
  }
  g_hold = 1;

  if (pthread_join((pthread_t)0x0ffffffeu, NULL) != ESRCH ||
      pthread_join(pthread_self(), NULL) != EDEADLK) {
    return fail(24);
  }
  if (pthread_attr_destroy(&attr) != 0) {
    return fail(25);
  }

  const char ok[] = "threads ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(8);
  }
  return 0;
}
