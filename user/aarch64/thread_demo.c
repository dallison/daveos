/*
 * Smoke test for in-process threads + pthreads on DaveOS.
 */
#include <aio.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <dlfcn.h>
#include <arpa/inet.h>
#include <davecc_daveos_syscalls.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libgen.h>
#include <strings.h>
#include <sys/pidfd.h>
#include <glob.h>
#include <iconv.h>
#include <locale.h>
#include <nl_types.h>
#include <regex.h>
#include <wchar.h>
#include <mqueue.h>
#include <netdb.h>
#include <netinet/in.h>
#include <semaphore.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <syslog.h>
#include <ucontext.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syscall.h>
#include <threads.h>
#include <time.h>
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

static int spin_flag(volatile int* slot, int want) {
  for (int i = 0; i < 1000000; i++) {
    if (*slot == want) return 1;
    thrd_yield();
  }
  return 0;
}

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static volatile int g_once_entered;
static volatile int g_once_release;
static volatile int g_once_n;

static void once_fn(void) {
  g_once_entered = 1;
  while (g_once_release == 0) {
    thrd_yield();
  }
  g_once_n++;
}

static void* once_call(void* arg) {
  (void)arg;
  if (pthread_once(&g_once, once_fn) != 0) return (void*)1;
  return NULL;
}

static pthread_rwlock_t g_rw = PTHREAD_RWLOCK_INITIALIZER;
static volatile int g_wr_entered;
static volatile int g_wr_got;

static void* wr_waiter(void* arg) {
  (void)arg;
  g_wr_entered = 1;
  if (pthread_rwlock_wrlock(&g_rw) != 0) return (void*)1;
  g_wr_got = 1;
  if (pthread_rwlock_unlock(&g_rw) != 0) return (void*)2;
  return NULL;
}

static pthread_mutex_t g_pt_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_timed_rc;
static volatile int g_timed_done;

static void add_ms(struct timespec* ts, long ms) {
  ts->tv_nsec += ms * 1000000L;
  while (ts->tv_nsec >= 1000000000L) {
    ts->tv_sec++;
    ts->tv_nsec -= 1000000000L;
  }
}

static void* timed_locker(void* arg) {
  (void)arg;
  struct timespec dl;
  if (clock_gettime(CLOCK_REALTIME, &dl) != 0) {
    g_timed_rc = EINVAL;
    g_timed_done = 1;
    return NULL;
  }
  add_ms(&dl, 50);
  g_timed_rc = pthread_mutex_timedlock(&g_pt_mtx, &dl);
  g_timed_done = 1;
  if (g_timed_rc == 0) pthread_mutex_unlock(&g_pt_mtx);
  return NULL;
}

static pthread_mutex_t g_cm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cc = PTHREAD_COND_INITIALIZER;
static volatile int g_cond_go;

static void* cond_signaler(void* arg) {
  (void)arg;
  while (g_cond_go == 0) thrd_yield();
  pthread_mutex_lock(&g_cm);
  pthread_cond_signal(&g_cc);
  pthread_mutex_unlock(&g_cm);
  return NULL;
}

static volatile sig_atomic_t g_sig_hits;
static volatile unsigned long g_sig_self;
static volatile int g_sig_stop;
static volatile int g_sig_release;
static volatile int g_sig_reblock;
static volatile int g_b_masked;
static volatile int g_a_up;
static volatile int g_b_up;

static void on_usr1(int sig) {
  (void)sig;
  g_sig_self = (unsigned long)pthread_self();
  g_sig_hits++;
}

static volatile int g_nproc_hold;

static int fail(int code);

struct PreadSlot {
  int fd;
  off_t off;
  char expect;
  volatile int bad;
};

/* Hammer one offset. A pread built from lseek/read/lseek loses this when
 * another thread seeks the same descriptor. */
static void* pread_racer(void* arg) {
  struct PreadSlot* s = (struct PreadSlot*)arg;
  struct timespec start;
  if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) {
    s->bad = 1;
    return (void*)1;
  }
  for (;;) {
    char c = 0;
    if (pread(s->fd, &c, 1, s->off) != 1 || c != s->expect) {
      s->bad = 1;
      return (void*)1;
    }
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
      s->bad = 1;
      return (void*)1;
    }
    long long dus =
        ((long long)now.tv_sec - (long long)start.tv_sec) * 1000000LL +
        ((long long)now.tv_nsec - (long long)start.tv_nsec) / 1000LL;
    if (dus >= 200000LL) break;
  }
  return NULL;
}

static int g_lock_fd;

static int setlk(int fd, short type, off_t start, off_t len, int cmd) {
  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  fl.l_type = type;
  fl.l_whence = SEEK_SET;
  fl.l_start = start;
  fl.l_len = len;
  return fcntl(fd, cmd, &fl);
}

static void* lock_waiter(void* arg) {
  (void)arg;
  if (setlk(g_lock_fd, F_WRLCK, 1, 1, F_SETLKW) != 0) return (void*)1;
  return NULL;
}

static int lock_fail(int fd, int code) {
  if (fd >= 0) close(fd);
  unlink("/tmp/lock_demo");
  return fail(code);
}

static int pread_fail(int fd, int code) {
  if (fd >= 0) close(fd);
  unlink("/tmp/pread_demo");
  return fail(code);
}

static unsigned long spin_ms(int ms) {
  struct timespec start;
  if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) return 0;
  unsigned long n = 0;
  for (;;) {
    n++;
    if ((n & 1023u) != 0) continue;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return n;
    long long dus =
        ((long long)now.tv_sec - (long long)start.tv_sec) * 1000000LL +
        ((long long)now.tv_nsec - (long long)start.tv_nsec) / 1000LL;
    if (dus >= (long long)ms * 1000LL) return n;
  }
}

static void* nproc_hold(void* arg) {
  (void)arg;
  while (g_nproc_hold == 0) {
    thrd_yield();
  }
  return NULL;
}

/* Sum tasks the way RLIMIT_NPROC does: non-exited threads for this uid, or
 * one for a zombie that no longer has a thread. Only visit published user
 * pids, even when pid_max is in the millions. */
static int nproc_now(void) {
  unsigned me = (unsigned)getuid();
  int total = 0;
  DIR* dir = opendir("/proc");
  if (dir == NULL) return 0;
  struct dirent* entry;
  while ((entry = readdir(dir)) != NULL) {
    char* end;
    unsigned long pid = strtoul(entry->d_name, &end, 10);
    if (*end != '\0' || pid == 0 || pid > DAVEOS_PID_CAP) continue;
    char path[32];
    snprintf(path, sizeof(path), "/proc/%lu/status", pid);

    int fd = open(path, O_RDONLY);
    if (fd < 0) continue;
    char buf[512];
    int used = 0;
    while (used < (int)sizeof(buf) - 1) {
      ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - (size_t)used);
      if (n <= 0) break;
      used += (int)n;
    }
    close(fd);
    buf[used] = '\0';

    int threads = 0;
    unsigned uid = 0;
    int saw_uid = 0;
    char* line = buf;
    while (*line != '\0') {
      char* nl = line;
      while (*nl != '\0' && *nl != '\n') nl++;
      char saved = *nl;
      *nl = '\0';
      if (line[0] == 'T' && line[1] == 'h' && line[2] == 'r' &&
          line[3] == 'e' && line[4] == 'a' && line[5] == 'd' &&
          line[6] == 's' && line[7] == ':' && line[8] == '\t') {
        threads = 0;
        for (char* p = line + 9; *p >= '0' && *p <= '9'; p++) {
          threads = threads * 10 + (*p - '0');
        }
      } else if (line[0] == 'U' && line[1] == 'i' && line[2] == 'd' &&
                 line[3] == ':' && line[4] == '\t') {
        uid = 0;
        saw_uid = 1;
        for (char* p = line + 5; *p >= '0' && *p <= '9'; p++) {
          uid = uid * 10u + (unsigned)(*p - '0');
        }
      }
      if (saved == '\0') break;
      line = nl + 1;
    }
    if (!saw_uid || uid != me) continue;
    /* An empty zombie still occupies one task. */
    total += threads > 0 ? threads : 1;
  }
  closedir(dir);
  return total;
}

static void* sig_worker(void* arg) {
  int block = (int)(intptr_t)arg;
  if (block) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &set, NULL) != 0) return (void*)1;
  }
  if (block) g_b_up = 1;
  else g_a_up = 1;
  while (g_sig_stop == 0) {
    if (block && g_sig_release) {
      sigset_t set;
      sigemptyset(&set);
      sigaddset(&set, SIGUSR1);
      pthread_sigmask(SIG_UNBLOCK, &set, NULL);
      g_sig_release = 0;
    }
    if (block && g_sig_reblock) {
      sigset_t set;
      sigemptyset(&set);
      sigaddset(&set, SIGUSR1);
      pthread_sigmask(SIG_BLOCK, &set, NULL);
      g_b_masked = 1;
      g_sig_reblock = 0;
    }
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
  pthread_attr_t actual;
  if (pthread_getattr_np(pthread_self(), &actual) != 0) return NULL;
  void* base;
  size_t size, guard;
  if (pthread_attr_getstack(&actual, &base, &size) != 0 ||
      pthread_attr_getguardsize(&actual, &guard) != 0 ||
      (uintptr_t)base != probe->lo || size != probe->hi - probe->lo ||
      guard != 0) {
    probe->ok = 0;
  }
  pthread_attr_destroy(&actual);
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

static int fail(int code);

static int maps_covers(unsigned long long addr) {
  int fd = open("/proc/self/maps", O_RDONLY);
  int used = 0;
  int hit = 0;
  char buf[8192];
  char* line;
  if (fd < 0) return 0;
  while (used < (int)sizeof(buf) - 1) {
    ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - (size_t)used);
    if (n <= 0) break;
    used += (int)n;
  }
  close(fd);
  buf[used] = '\0';
  line = buf;
  while (*line != '\0') {
    char* nl = line;
    struct MapSpan span;
    char saved;
    while (*nl != '\0' && *nl != '\n') nl++;
    saved = *nl;
    *nl = '\0';
    if (parse_map(line, &span) && addr >= span.start && addr < span.end) {
      hit = 1;
    }
    if (saved == '\0') break;
    line = nl + 1;
  }
  return hit;
}

static void* open_plug174(void) {
  void* h = dlopen("/lib/libplug.so", RTLD_NOW);
  if (h == NULL) h = dlopen("/bin/libplug.so", RTLD_NOW);
  return h;
}

static int check_174(void) {
  void* missing = dlopen("/no/such/lib174.so", RTLD_NOW);
  char* err;
  void* first;
  void* second;
  int (*add)(int, int);
  void (*set_mark)(int*);
  int (*answer)(void);
  void* add_sym;
  int mark;
  unsigned long long add_addr;
  if (missing != NULL) return fail(194);
  err = dlerror();
  if (err == NULL || strcmp(err, "/no/such/lib174.so: file not found") != 0) {
    return fail(194);
  }
  if (dlerror() != NULL) return fail(195);

  first = open_plug174();
  if (first == NULL) return fail(196);
  if (dlsym(first, "no_such_symbol") != NULL) return fail(196);
  err = dlerror();
  if (err == NULL || strcmp(err, "symbol not found: no_such_symbol") != 0) {
    return fail(196);
  }
  add_sym = dlsym(first, "plug_add");
  add = (int (*)(int, int))add_sym;
  set_mark = (void (*)(int*))dlsym(first, "plug_set_mark");
  answer = (int (*)(void))dlsym(first, "plug_answer");
  if (add == NULL || set_mark == NULL || answer == NULL) return fail(197);
  if (dlerror() != NULL) return fail(197);
  if (add(20, 22) != 42 || answer() != 42) return fail(197);

  second = open_plug174();
  if (second == NULL || second != first) return fail(198);
  mark = 0;
  set_mark(&mark);
  if (dlclose(second) != 0 || mark != 0 || add(1, 2) != 3) return fail(198);
  add_addr = (unsigned long long)(uintptr_t)add_sym;
  if (!maps_covers(add_addr)) return fail(199);
  if (dlclose(first) != 0 || mark != 0x174) return fail(199);
  if (maps_covers(add_addr)) return fail(199);
  if (dlclose(first) == 0) return fail(200);
  err = dlerror();
  if (err == NULL || strcmp(err, "bad handle") != 0) return fail(200);
  return 0;
}

static int text_has(const char* hay, const char* needle) {
  int i = 0;
  int nlen = 0;
  if (hay == NULL || needle == NULL) return 0;
  while (needle[nlen] != '\0') nlen++;
  if (nlen == 0) return 0;
  while (hay[i] != '\0') {
    int k = 0;
    while (k < nlen && hay[i + k] != '\0' && hay[i + k] == needle[k]) k++;
    if (k == nlen) return 1;
    i++;
  }
  return 0;
}

static int read_syslog(char* buf, int cap) {
  int fd;
  int n = 0;
  off_t end;
  if (buf == NULL || cap < 2) return -1;
  fd = open("/var/log/syslog", O_RDONLY);
  if (fd < 0) return -1;
  end = lseek(fd, 0, SEEK_END);
  if (end > (off_t)(cap - 1)) {
    (void)lseek(fd, end - (off_t)(cap - 1), SEEK_SET);
  } else {
    (void)lseek(fd, 0, SEEK_SET);
  }
  while (n < cap - 1) {
    ssize_t r = read(fd, buf + n, (size_t)(cap - 1 - n));
    if (r <= 0) break;
    n += (int)r;
  }
  buf[n] = '\0';
  close(fd);
  return n;
}

static int log_contains(const char* needle) {
  char buf[4096];
  if (read_syslog(buf, (int)sizeof(buf)) <= 0) return 0;
  return text_has(buf, needle);
}

static int log_wait(const char* needle) {
  int i;
  for (i = 0; i < 50; i++) {
    if (log_contains(needle)) return 1;
    usleep(10000);
  }
  return 0;
}

/* A log line contains |must| and, when |banned| is set, not |banned|. */
static int log_line(const char* must, const char* banned) {
  char buf[4096];
  char* p;
  if (read_syslog(buf, (int)sizeof(buf)) <= 0) return 0;
  p = buf;
  while (*p != '\0') {
    char* end = p;
    char saved;
    int has;
    int bad;
    while (*end != '\0' && *end != '\n') end++;
    saved = *end;
    *end = '\0';
    has = text_has(p, must);
    bad = banned != NULL && text_has(p, banned);
    *end = saved;
    if (has && !bad) return 1;
    if (saved == '\0') break;
    p = end + 1;
  }
  return 0;
}

static void stop_syslogd(int pid) {
  int status = 0;
  if (pid <= 0) return;
  (void)kill(pid, SIGTERM);
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

static int start_syslogd(void) {
  int pid;
  int i;
  pid = (int)fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    execl("/sbin/syslogd", "syslogd", "-n", (char*)0);
    _exit(127);
  }
  for (i = 0; i < 100; i++) {
    if (access("/dev/log", F_OK) == 0) return pid;
    usleep(10000);
  }
  stop_syslogd(pid);
  return -1;
}

static int send_devlog(const char* msg) {
  int fd;
  struct sockaddr_un addr;
  if (msg == NULL) return -1;
  fd = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, "/dev/log", sizeof("/dev/log"));
  if (sendto(fd, msg, strlen(msg), 0, (struct sockaddr*)&addr, sizeof(addr)) <
      0) {
    close(fd);
    return -1;
  }
  close(fd);
  return 0;
}

static int fail_syslog(int pid, int code) {
  closelog();
  setlogmask(0xff);
  stop_syslogd(pid);
  return fail(code);
}

static int check_175(void) {
  int daemon;
  int prev;
  int saved;
  int fds[2];
  int self;
  int n;
  int v;
  int dn;
  int used;
  char digits[12];
  char pidmark[32];
  char errbuf[160];
  daemon = start_syslogd();
  if (daemon < 0) return fail(201);

  openlog("keep175", 0, LOG_USER);
  openlog(NULL, 0, LOG_USER);
  syslog(LOG_ERR, "hello %d", 175);
  if (!log_wait("<11>1 ") || !log_wait("keep175 - -") ||
      !log_wait("hello 175")) {
    return fail_syslog(daemon, 201);
  }

  closelog();
  openlog("pid175", LOG_PID | LOG_NDELAY, LOG_USER);
  syslog(LOG_INFO, "withpid");
  self = (int)getpid();
  n = 0;
  pidmark[n++] = 'p';
  pidmark[n++] = 'i';
  pidmark[n++] = 'd';
  pidmark[n++] = '1';
  pidmark[n++] = '7';
  pidmark[n++] = '5';
  pidmark[n++] = ' ';
  dn = 0;
  v = self;
  if (v <= 0) digits[dn++] = '0';
  while (v > 0 && dn < (int)sizeof(digits)) {
    digits[dn++] = (char)('0' + (v % 10));
    v /= 10;
  }
  while (dn > 0 && n + 8 < (int)sizeof(pidmark)) pidmark[n++] = digits[--dn];
  pidmark[n++] = ' ';
  pidmark[n++] = '-';
  pidmark[n++] = ' ';
  pidmark[n++] = '-';
  pidmark[n] = '\0';
  if (!log_wait(pidmark) || !log_wait("withpid")) {
    return fail_syslog(daemon, 202);
  }

  prev = setlogmask(LOG_MASK(LOG_ERR));
  if (prev != 0xff) return fail_syslog(daemon, 203);
  syslog(LOG_DEBUG, "hide175");
  syslog(LOG_ERR, "show175");
  if (setlogmask(0) != LOG_MASK(LOG_ERR)) return fail_syslog(daemon, 203);
  setlogmask(0xff);
  if (!log_wait("show175") || log_contains("hide175")) {
    return fail_syslog(daemon, 203);
  }

  openlog("fac175", 0, LOG_LOCAL0);
  syslog(LOG_INFO, "local175");
  if (!log_wait("<134>1 ") || !log_wait("fac175 - -") ||
      !log_wait("local175")) {
    return fail_syslog(daemon, 204);
  }
  closelog();
  syslog(LOG_INFO, "bare175");
  if (!log_wait("bare175") || !log_line("bare175", "fac175")) {
    return fail_syslog(daemon, 204);
  }

  if (pipe(fds) != 0) return fail_syslog(daemon, 205);
  saved = dup(2);
  if (saved < 0 || dup2(fds[1], 2) < 0) {
    close(fds[0]);
    close(fds[1]);
    return fail_syslog(daemon, 205);
  }
  openlog("p175", LOG_PERROR, LOG_USER);
  syslog(LOG_NOTICE, "perror %d", 7);
  dup2(saved, 2);
  close(saved);
  close(fds[1]);
  used = 0;
  while (used < (int)sizeof(errbuf) - 1) {
    ssize_t r = read(fds[0], errbuf + used, sizeof(errbuf) - 1 - (size_t)used);
    if (r <= 0) break;
    used += (int)r;
  }
  errbuf[used] = '\0';
  close(fds[0]);
  if (!log_wait("<13>1 ") || !log_wait("perror 7") ||
      !text_has(errbuf, "perror 7")) {
    return fail_syslog(daemon, 205);
  }

  if (send_devlog("<13>Dec  3 11:00:00 testhost raw3164: mark3164") != 0 ||
      !log_wait("mark3164")) {
    return fail_syslog(daemon, 206);
  }

  closelog();
  setlogmask(0xff);
  stop_syslogd(daemon);
  return 0;
}

static int check_176(void) {
  sigset_t set;
  char buf;
  char* argv[2];
  char* envp[1];
  int pipes[2];
  int fd;
  int on;

  sigemptyset(&set);
  errno = 0;
  if (sigprocmask(99, &set, NULL) != -1 || errno != EINVAL) return fail(207);

  errno = 0;
  if (open("/no/such/file-176", O_RDONLY) != -1 || errno != ENOENT) {
    return fail(208);
  }

  errno = 0;
  if (close(-1) != -1 || errno != EINVAL) return fail(209);

  if (mkdir("/tmp/e176", 0755) != 0 && errno != EEXIST) return fail(210);
  errno = 0;
  if (mkdir("/tmp/e176", 0755) != -1 || errno != EEXIST) return fail(211);

  argv[0] = (char*)"missing176";
  argv[1] = NULL;
  envp[0] = NULL;
  errno = 0;
  if (execve("/no/such/exec-176", argv, envp) != -1 || errno != ENOENT) {
    return fail(212);
  }

  errno = 0;
  if (read(-1, &buf, 1) != -1 || (errno != EINVAL && errno != EBADF)) {
    return fail(213);
  }

  if (pipe(pipes) != 0) return fail(214);
  errno = 0;
  if (lseek(pipes[0], 0, SEEK_SET) != -1 || errno != ESPIPE) {
    close(pipes[0]);
    close(pipes[1]);
    return fail(215);
  }
  close(pipes[0]);
  close(pipes[1]);

  fd = open("/tmp/e176file", O_CREAT | O_RDWR, 0644);
  if (fd < 0) return fail(216);
  on = 1;
  if (ioctl(fd, FIONBIO, &on) != 0) {
    close(fd);
    return fail(216);
  }
  errno = 0;
  if (ioctl(fd, FIONBIO, (void*)1) != -1 || errno != EFAULT) {
    close(fd);
    return fail(217);
  }
  close(fd);
  return 0;
}

extern int daveos_ucontext_layout_ok(void);

static int u177_a;
static int u177_b;
static int u177_ran;

static void u177_body(unsigned long a, unsigned long b) {
  u177_a = (int)a;
  u177_b = (int)b;
  u177_ran = 1;
}

static int check_177(void) {
  ucontext_t here;
  ucontext_t child;
  ucontext_t back;
  void* stack;
  volatile int phase;

  if (!daveos_ucontext_layout_ok()) return fail(218);
  errno = 0;
  if (getcontext(NULL) != -1 || errno != EINVAL) return fail(219);

  phase = 0;
  if (getcontext(&here) != 0) return fail(220);
  if (phase == 0) {
    phase = 1;
    setcontext(&here);
    return fail(220);
  }
  if (phase != 1) return fail(220);

  stack = malloc(SIGSTKSZ);
  if (stack == NULL) return fail(221);
  u177_ran = 0;
  if (getcontext(&child) != 0) {
    free(stack);
    return fail(222);
  }
  child.uc_link = &back;
  child.uc_stack.ss_sp = stack;
  child.uc_stack.ss_size = SIGSTKSZ;
  child.uc_stack.ss_flags = 0;
  makecontext(&child, (void (*)(void))u177_body, 2, (unsigned long)17,
              (unsigned long)7);
  if (swapcontext(&back, &child) != 0 || u177_ran != 1 || u177_a != 17 ||
      u177_b != 7) {
    free(stack);
    return fail(223);
  }
  free(stack);
  return 0;
}

static int check_178(void) {
  void* rwx;
  uint32_t* code;
  void (*fn)(void);
  void* hole;
  int* shared;
  pid_t kid;
  int st;
  int fd;
  char* filep;
  char* fileq;
  char buf[4];
  char* pop;
  ssize_t nread;

  rwx = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (rwx == MAP_FAILED) {
    /* W^X refuses a writable executable mapping. */
  } else {
    code = (uint32_t*)rwx;
    *code = 0xD65F03C0u; /* ret */
    fn = (void (*)(void))code;
    fn();
    munmap(rwx, 4096);
  }

  hole = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
              -1, 0);
  if (hole == MAP_FAILED) return fail(225);
  if (munmap(hole, 4096) != 0) return fail(225);
  errno = 0;
  if (mprotect(hole, 4096, PROT_READ) != -1 || errno != ENOMEM) return fail(226);

  shared = (int*)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (shared == MAP_FAILED) return fail(227);
  *shared = 1;
  kid = fork();
  if (kid < 0) {
    munmap(shared, 4096);
    return fail(227);
  }
  if (kid == 0) {
    *shared = 2;
    _exit(0);
  }
  st = 0;
  if (waitpid(kid, &st, 0) != kid || *shared != 2) {
    munmap(shared, 4096);
    return fail(228);
  }
  munmap(shared, 4096);

  fd = open("/tmp/m178", O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return fail(229);
  if (write(fd, "abcd", 4) != 4) {
    close(fd);
    return fail(229);
  }
  filep = (char*)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (filep == MAP_FAILED || filep[0] != 'a') {
    close(fd);
    return fail(230);
  }
  filep[0] = 'Z';
  fileq = (char*)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (fileq == MAP_FAILED || fileq[0] != 'Z') {
    munmap(filep, 4096);
    close(fd);
    return fail(231);
  }
  if (msync(filep, 4096, MS_SYNC) != 0) {
    munmap(filep, 4096);
    munmap(fileq, 4096);
    close(fd);
    return fail(232);
  }
  if (lseek(fd, 0, SEEK_SET) != 0) {
    munmap(filep, 4096);
    munmap(fileq, 4096);
    close(fd);
    return fail(233);
  }
  nread = read(fd, buf, 4);
  munmap(filep, 4096);
  munmap(fileq, 4096);
  close(fd);
  if (nread != 4 || buf[0] != 'Z' || buf[1] != 'b') return fail(233);

  pop = (char*)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
  if (pop == MAP_FAILED) return fail(234);
  pop[0] = 3;
  munmap(pop, 4096);
  pop = (char*)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (pop == MAP_FAILED) return fail(235);
  pop[0] = 4;
  munmap(pop, 4096);

  errno = 0;
  if (msync(hole, 4096, MS_SYNC) != -1 || errno != ENOMEM) return fail(236);

  errno = 0;
  if (mlockall(MCL_ONFAULT) != -1 || errno != EINVAL) return fail(237);
  if (mlockall(MCL_FUTURE | MCL_ONFAULT) != 0) return fail(238);
  pop = (char*)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (pop == MAP_FAILED) {
    munlockall();
    return fail(238);
  }
  pop[0] = 5;
  munmap(pop, 4096);
  if (munlockall() != 0) return fail(239);
  return 0;
}

static int read_vmlck(void) {
  char buf[1024];
  char* p;
  int fd;
  int n;
  int value;
  fd = open("/proc/self/status", O_RDONLY);
  if (fd < 0) return -1;
  n = (int)read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = '\0';
  p = buf;
  while (*p != '\0') {
    if (strncmp(p, "VmLck:", 6) == 0) {
      p += 6;
      while (*p == ' ' || *p == '\t') p++;
      value = 0;
      while (*p >= '0' && *p <= '9') {
        value = value * 10 + (*p - '0');
        p++;
      }
      return value;
    }
    while (*p != '\0' && *p != '\n') p++;
    if (*p == '\n') p++;
  }
  return -1;
}

static int read_kb_file(const char* path, const char* key) {
  char buf[4096];
  char* p;
  int fd;
  int n;
  int value;
  size_t klen;
  fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  n = (int)read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = '\0';
  klen = strlen(key);
  p = buf;
  while (*p != '\0') {
    if (strncmp(p, key, klen) == 0) {
      p += klen;
      while (*p == ' ' || *p == '\t') p++;
      if (*p < '0' || *p > '9') return -1;
      value = 0;
      while (*p >= '0' && *p <= '9') {
        value = value * 10 + (*p - '0');
        p++;
      }
      return value;
    }
    while (*p != '\0' && *p != '\n') p++;
    if (*p == '\n') p++;
  }
  return -1;
}

static int read_committed(void) {
  return read_kb_file("/proc/meminfo", "Committed_AS:");
}

static int read_rss(void) {
  return read_kb_file("/proc/self/status", "VmRSS:");
}

static int check_181(void) {
  char* page;
  char* fresh;
  void* hole;
  unsigned char resident[2] = {0, 0xaa};
  int before;
  int after;

  page = (char*)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (page == MAP_FAILED) return fail(240);
  page[0] = 0x5a;
  if (mincore(page, 1, resident) != 0 || !(resident[0] & 1) ||
      resident[1] != 0xaa) {
    munmap(page, 4096);
    return fail(516);
  }
  if (mincore(page + 1, 1, resident) != -1 || errno != EINVAL) {
    munmap(page, 4096);
    return fail(517);
  }
  errno = 0;
  if (posix_madvise(page, 4096, 99) != -1 || errno != EINVAL) {
    munmap(page, 4096);
    return fail(241);
  }
  if (posix_madvise(page, 4096, POSIX_MADV_DONTNEED) != 0) {
    munmap(page, 4096);
    return fail(242);
  }
  if (mincore(page, 4096, resident) != 0 || (resident[0] & 1)) {
    munmap(page, 4096);
    return fail(518);
  }
  if (page[0] != 0) {
    munmap(page, 4096);
    return fail(243);
  }
  if (posix_madvise(page, 4096, POSIX_MADV_WILLNEED) != 0) {
    munmap(page, 4096);
    return fail(244);
  }
  page[0] = 1;

  hole = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
              -1, 0);
  if (hole == MAP_FAILED) {
    munmap(page, 4096);
    return fail(245);
  }
  if (munmap(hole, 4096) != 0) {
    munmap(page, 4096);
    return fail(245);
  }
  if (mincore(hole, 4096, resident) != -1 || errno != ENOMEM) {
    munmap(page, 4096);
    return fail(519);
  }
  errno = 0;
  if (posix_madvise(hole, 4096, POSIX_MADV_NORMAL) != -1 || errno != ENOMEM) {
    munmap(page, 4096);
    return fail(245);
  }

  before = read_vmlck();
  if (before < 0) {
    munmap(page, 4096);
    return fail(246);
  }
  if (mlockall(MCL_CURRENT | MCL_ONFAULT) != 0) {
    munmap(page, 4096);
    return fail(247);
  }
  after = read_vmlck();
  if (after <= before) {
    munlockall();
    munmap(page, 4096);
    return fail(248);
  }
  page[1] = 2;
  fresh = (char*)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (fresh == MAP_FAILED) {
    munlockall();
    munmap(page, 4096);
    return fail(249);
  }
  fresh[0] = 3;
  munmap(fresh, 4096);
  if (munlockall() != 0) {
    munmap(page, 4096);
    return fail(250);
  }
  if (read_vmlck() != 0) {
    munmap(page, 4096);
    return fail(250);
  }
  munmap(page, 4096);

  {
    int limit;
    int committed;
    int after;
    size_t over;
    void* big;
    void* reserved;
    void* noreplace;
    void* ro;
    char* fmap;
    char filebytes[8192];
    char got;
    int fd;
    int rss0;
    int rss1;
    int c0;
    pid_t kid;
    int st;

    limit = read_kb_file("/proc/meminfo", "CommitLimit:");
    committed = read_committed();
    if (limit < 0 || committed < 0 || committed > limit) return fail(251);
    /* Ask for more than CommitLimit so ENOMEM is the charge check. */
    over = (size_t)(limit - committed + 4) * 1024u;
    if (over > 0) {
      errno = 0;
      big = mmap(NULL, over, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (big != MAP_FAILED || errno != ENOMEM) {
        if (big != MAP_FAILED) munmap(big, over);
        return fail(252);
      }
      if (read_committed() != committed) return fail(253);
    }

    reserved = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserved == MAP_FAILED) return fail(254);
    if (read_committed() != committed + 8) {
      munmap(reserved, 8192);
      return fail(255);
    }
    noreplace = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (noreplace == MAP_FAILED) {
      munmap(reserved, 8192);
      return fail(256);
    }
    ((char*)noreplace)[0] = 1;
    if (read_committed() != committed + 8) {
      munmap(noreplace, 8192);
      munmap(reserved, 8192);
      return fail(257);
    }
    munmap(noreplace, 8192);
    munmap(reserved, 8192);
    if (read_committed() != committed) return fail(258);

    ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ro == MAP_FAILED || read_committed() != committed) {
      if (ro != MAP_FAILED) munmap(ro, 4096);
      return fail(259);
    }
    if (mprotect(ro, 4096, PROT_READ | PROT_WRITE) != 0 ||
        read_committed() != committed + 4) {
      munmap(ro, 4096);
      return fail(260);
    }
    if (mprotect(ro, 4096, PROT_READ) != 0 || read_committed() != committed) {
      munmap(ro, 4096);
      return fail(261);
    }
    munmap(ro, 4096);

    fd = open("/tmp/m181", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return fail(262);
    memset(filebytes, 'A', 4096);
    memset(filebytes + 4096, 'B', 4096);
    if (write(fd, filebytes, sizeof(filebytes)) != (ssize_t)sizeof(filebytes)) {
      close(fd);
      return fail(262);
    }
    rss0 = read_rss();
    c0 = read_committed();
    fmap = (char*)mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (fmap == MAP_FAILED || read_committed() != c0 + 8 || read_rss() != rss0) {
      if (fmap != MAP_FAILED) munmap(fmap, 8192);
      close(fd);
      return fail(263);
    }
    if (pwrite(fd, "C", 1, 0) != 1) {
      munmap(fmap, 8192);
      close(fd);
      return fail(264);
    }
    close(fd);
    if (fmap[0] != 'C' || fmap[4096] != 'B') {
      munmap(fmap, 8192);
      return fail(265);
    }
    rss1 = read_rss();
    if (rss1 != rss0 + 8) {
      munmap(fmap, 8192);
      return fail(266);
    }
    fmap[0] = 'Z';
    fd = open("/tmp/m181", O_RDONLY);
    got = 0;
    if (fd < 0 || pread(fd, &got, 1, 0) != 1 || got != 'C') {
      if (fd >= 0) close(fd);
      munmap(fmap, 8192);
      return fail(267);
    }
    close(fd);
    if (posix_madvise(fmap, 4096, POSIX_MADV_DONTNEED) != 0 || fmap[0] != 'C') {
      munmap(fmap, 8192);
      return fail(268);
    }
    if (msync(fmap, 8192, MS_SYNC) != 0) {
      munmap(fmap, 8192);
      return fail(269);
    }
    fmap[0] = 'Q';
    kid = fork();
    if (kid < 0) {
      munmap(fmap, 8192);
      return fail(270);
    }
    if (kid == 0) {
      if (fmap[0] != 'Q' || fmap[4096] != 'B') _exit(1);
      _exit(0);
    }
    st = 0;
    if (waitpid(kid, &st, 0) != kid || st != 0) {
      munmap(fmap, 8192);
      return fail(271);
    }
    munmap(fmap, 8192);
    if (read_committed() != c0) return fail(272);

    fd = open("/tmp/m181", O_RDONLY);
    if (fd < 0) return fail(273);
    after = read_committed();
    rss0 = read_rss();
    fmap = (char*)mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, fd, 0);
    if (fmap == MAP_FAILED || read_committed() != after || read_rss() != rss0) {
      if (fmap != MAP_FAILED) munmap(fmap, 8192);
      close(fd);
      return fail(273);
    }
    if (posix_madvise(fmap, 8192, POSIX_MADV_WILLNEED) != 0 ||
        read_rss() != rss0 + 8 || fmap[0] != 'C' || fmap[4096] != 'B') {
      munmap(fmap, 8192);
      close(fd);
      return fail(275);
    }
    munmap(fmap, 8192);
    rss0 = read_rss();
    fmap = (char*)mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_POPULATE, fd, 0);
    if (fmap == MAP_FAILED || fmap[0] != 'C' || fmap[4096] != 'B' ||
        read_rss() != rss0 + 8) {
      if (fmap != MAP_FAILED) munmap(fmap, 8192);
      close(fd);
      return fail(276);
    }
    munmap(fmap, 8192);
    close(fd);
    unlink("/tmp/m181");
  }
  return 0;
}

static int check_182(void) {
  const char* path = "/tmp/m182";
  const char* link = "/tmp/m182l";
  unlink(path);
  unlink(link);
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return fail(277);
  if (write(fd, "abcdefghij", 10) != 10) {
    close(fd);
    return fail(278);
  }
  if (symlink(path, link) != 0) {
    close(fd);
    return fail(279);
  }
  int lfd = open(link, O_RDONLY | O_NOFOLLOW);
  if (lfd >= 0 || errno != ELOOP) {
    if (lfd >= 0) close(lfd);
    close(fd);
    return fail(280);
  }
  lfd = open(link, O_RDONLY);
  char b = 0;
  if (lfd < 0 || read(lfd, &b, 1) != 1 || b != 'a') {
    if (lfd >= 0) close(lfd);
    close(fd);
    return fail(281);
  }
  close(lfd);
  int nfd = open(path, O_RDONLY | O_NOFOLLOW);
  if (nfd < 0) {
    close(fd);
    return fail(282);
  }
  close(nfd);
  pid_t me = getpid();
  if (fcntl(fd, F_SETOWN, (int)me) != 0 || fcntl(fd, F_GETOWN, 0) != me) {
    close(fd);
    return fail(283);
  }
  if (fcntl(fd, F_SETOWN, 999999) != -1 || errno != ESRCH) {
    close(fd);
    return fail(284);
  }
  if (fcntl(fd, F_GETOWN, 0) != me) {
    close(fd);
    return fail(285);
  }
  if (fsync(fd) != 0 || fdatasync(fd) != 0) {
    close(fd);
    return fail(286);
  }
  int p[2];
  if (pipe(p) != 0) {
    close(fd);
    return fail(287);
  }
  if (fsync(p[0]) != -1 || errno != EINVAL) {
    close(p[0]);
    close(p[1]);
    close(fd);
    return fail(288);
  }
  close(p[0]);
  close(p[1]);
  sync();
  if (truncate(path, 4) != 0) {
    close(fd);
    return fail(289);
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != 4) {
    close(fd);
    return fail(290);
  }
  if (lseek(fd, 0, SEEK_SET) != 0) {
    close(fd);
    return fail(291);
  }
  char buf[8];
  memset(buf, 1, sizeof(buf));
  if (read(fd, buf, 8) != 4 || memcmp(buf, "abcd", 4) != 0) {
    close(fd);
    return fail(292);
  }
  if (truncate(link, 2) != 0) {
    close(fd);
    return fail(293);
  }
  if (fstat(fd, &st) != 0 || st.st_size != 2) {
    close(fd);
    return fail(294);
  }
  if (posix_fallocate(fd, 0, 64) != 0) {
    close(fd);
    return fail(295);
  }
  if (fstat(fd, &st) != 0 || st.st_size != 64) {
    close(fd);
    return fail(296);
  }
  if (pread(fd, buf, 1, 10) != 1 || buf[0] != 0) {
    close(fd);
    return fail(297);
  }
  if (posix_fallocate(fd, -1, 4) != EINVAL) {
    close(fd);
    return fail(298);
  }
  if (posix_fadvise(fd, 0, 0, POSIX_FADV_NORMAL) != 0 ||
      posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) != 0) {
    close(fd);
    return fail(299);
  }
  if (posix_fadvise(fd, 0, 0, 99) != EINVAL) {
    close(fd);
    return fail(300);
  }
  if (pipe(p) != 0) {
    close(fd);
    return fail(301);
  }
  int adv = posix_fadvise(p[0], 0, 0, POSIX_FADV_NORMAL);
  close(p[0]);
  close(p[1]);
  if (adv != ESPIPE) {
    close(fd);
    return fail(302);
  }
  close(fd);
  unlink(link);
  unlink(path);
  return 0;
}

static volatile int g183_sig;
static volatile int g183_timer_thr;
static volatile unsigned long g183_sink;

static void on_183(int sig) { g183_sig = sig; }

static void on_183_segv(int sig) { _exit(sig == SIGSEGV ? 0 : 4); }

static void on_183_timer_thr(union sigval v) { g183_timer_thr = v.sival_int; }

/* Spin in EL0 so scheduler ticks charge ITIMER_VIRTUAL / ITIMER_PROF, until
 * |want| is delivered or |budget_sec| wall seconds pass. Returns 0 on signal. */
static int burn_until_signal(volatile int* flag, int want, int budget_sec) {
  struct timespec s0, n0;
  if (clock_gettime(CLOCK_MONOTONIC, &s0) != 0) return -1;
  while (*flag != want) {
    for (int k = 0; k < 2000000; k++) {
      g183_sink += (unsigned long)k;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &n0) != 0 ||
        n0.tv_sec - s0.tv_sec > budget_sec) {
      return -1;
    }
  }
  return 0;
}

static int check_183(void) {
  if (alarm(0) != 0) return fail(303);
  if (alarm(50) != 0) return fail(304);
  unsigned left = alarm(0);
  if (left < 40 || left > 50) return fail(305);

  if (signal(SIGALRM, on_183) == SIG_ERR) return fail(306);
  if (signal(SIGUSR1, on_183) == SIG_ERR) return fail(307);
  if (signal(SIGUSR2, on_183) == SIG_ERR) return fail(308);
  g183_sig = 0;
  struct itimerval it;
  memset(&it, 0, sizeof(it));
  it.it_value.tv_usec = 20000;
  if (setitimer(ITIMER_REAL, &it, NULL) != 0) return fail(309);
  if (pause() != -1 || errno != EINTR || g183_sig != SIGALRM) return fail(310);

  sigset_t block;
  sigset_t pending;
  sigemptyset(&block);
  sigaddset(&block, SIGUSR1);
  if (sigprocmask(SIG_BLOCK, &block, NULL) != 0) return fail(311);
  g183_sig = 0;
  if (kill(getpid(), SIGUSR1) != 0) return fail(312);
  if (sigpending(&pending) != 0 || !sigismember(&pending, SIGUSR1) ||
      g183_sig != 0) {
    return fail(313);
  }
  int got = 0;
  if (sigwait(&block, &got) != 0 || got != SIGUSR1) return fail(314);
  if (sigpending(&pending) != 0 || sigismember(&pending, SIGUSR1)) return fail(315);

  union sigval val;
  val.sival_int = 7;
  if (sigqueue(getpid(), SIGUSR1, val) != 0) return fail(316);
  val.sival_int = 9;
  if (sigqueue(getpid(), SIGUSR1, val) != 0) return fail(317);
  siginfo_t info;
  memset(&info, 0, sizeof(info));
  if (sigtimedwait(&block, &info, NULL) != SIGUSR1 || info.si_value != 7) {
    return fail(318);
  }
  memset(&info, 0, sizeof(info));
  if (sigtimedwait(&block, &info, NULL) != SIGUSR1 || info.si_value != 9) {
    return fail(319);
  }
  struct timespec zero;
  memset(&zero, 0, sizeof(zero));
  if (sigtimedwait(&block, &info, &zero) != -1 || errno != EAGAIN) return fail(320);
  if (sigprocmask(SIG_UNBLOCK, &block, NULL) != 0) return fail(321);

  sigset_t empty;
  sigset_t usr2;
  sigset_t now;
  sigemptyset(&empty);
  sigemptyset(&usr2);
  sigaddset(&usr2, SIGUSR2);
  if (sigprocmask(SIG_BLOCK, &usr2, NULL) != 0) return fail(322);
  g183_sig = 0;
  if (kill(getpid(), SIGUSR2) != 0) return fail(323);
  if (sigsuspend(&empty) != -1 || errno != EINTR || g183_sig != SIGUSR2) {
    return fail(324);
  }
  if (sigprocmask(SIG_SETMASK, NULL, &now) != 0 || !sigismember(&now, SIGUSR2)) {
    return fail(325);
  }
  if (sigprocmask(SIG_UNBLOCK, &usr2, NULL) != 0) return fail(326);

  /* Realtime signals (SIGRTMIN..SIGRTMAX) queue rather than coalesce. */
  if (signal(SIGRTMIN, on_183) == SIG_ERR) return fail(341);
  sigset_t rt;
  sigemptyset(&rt);
  sigaddset(&rt, SIGRTMIN);
  if (sigprocmask(SIG_BLOCK, &rt, NULL) != 0) return fail(342);
  val.sival_int = 101;
  if (sigqueue(getpid(), SIGRTMIN, val) != 0) return fail(343);
  val.sival_int = 202;
  if (sigqueue(getpid(), SIGRTMIN, val) != 0) return fail(344);
  memset(&info, 0, sizeof(info));
  if (sigtimedwait(&rt, &info, NULL) != SIGRTMIN || info.si_value != 101) {
    return fail(345);
  }
  memset(&info, 0, sizeof(info));
  if (sigtimedwait(&rt, &info, NULL) != SIGRTMIN || info.si_value != 202) {
    return fail(346);
  }
  if (sigtimedwait(&rt, &info, &zero) != -1 || errno != EAGAIN) return fail(347);
  /* kill() of a realtime signal queues each instance (not coalesced). */
  if (kill(getpid(), SIGRTMIN) != 0) return fail(348);
  if (kill(getpid(), SIGRTMIN) != 0) return fail(349);
  if (sigpending(&pending) != 0 || !sigismember(&pending, SIGRTMIN)) {
    return fail(350);
  }
  memset(&info, 0, sizeof(info));
  if (sigtimedwait(&rt, &info, &zero) != SIGRTMIN) return fail(351);
  memset(&info, 0, sizeof(info));
  if (sigtimedwait(&rt, &info, &zero) != SIGRTMIN) return fail(352);
  if (sigtimedwait(&rt, &info, &zero) != -1 || errno != EAGAIN) return fail(353);
  if (sigprocmask(SIG_UNBLOCK, &rt, NULL) != 0) return fail(354);

  struct sigevent sev;
  /* timer_create(SIGEV_THREAD): libc uses a blocked signal-64 waiter thread
   * (like mq_notify) and runs the notify function on its own thread. */
  memset(&sev, 0, sizeof(sev));
  sev.sigev_notify = SIGEV_THREAD;
  sev.sigev_notify_function = on_183_timer_thr;
  sev.sigev_value.sival_int = 183;
  timer_t thr_tid = 0;
  g183_timer_thr = 0;
  if (timer_create(CLOCK_MONOTONIC, &sev, &thr_tid) != 0) return fail(327);
  struct itimerspec tts;
  memset(&tts, 0, sizeof(tts));
  tts.it_value.tv_nsec = 20000000; /* 20 ms one-shot */
  if (timer_settime(thr_tid, 0, &tts, NULL) != 0) return fail(355);
  {
    struct timespec s0, n0, pause_ts;
    pause_ts.tv_sec = 0;
    pause_ts.tv_nsec = 20000000;
    if (clock_gettime(CLOCK_MONOTONIC, &s0) != 0) return fail(356);
    while (g183_timer_thr != 183) {
      /* Sleep, don't only yield: the note waiter needs CPU on a 1-CPU guest. */
      (void)nanosleep(&pause_ts, NULL);
      if (clock_gettime(CLOCK_MONOTONIC, &n0) != 0 ||
          n0.tv_sec - s0.tv_sec > 2) {
        return fail(357);
      }
    }
  }
  if (timer_delete(thr_tid) != 0) return fail(358);

  memset(&sev, 0, sizeof(sev));
  sev.sigev_notify = SIGEV_SIGNAL;
  sev.sigev_signo = SIGUSR1;
  timer_t tid = 0;
  if (timer_create(CLOCK_MONOTONIC, &sev, &tid) != 0) return fail(328);
  struct itimerspec ts;
  memset(&ts, 0, sizeof(ts));
  ts.it_value.tv_nsec = 20000000;
  g183_sig = 0;
  if (timer_settime(tid, 0, &ts, NULL) != 0) return fail(329);
  if (pause() != -1 || errno != EINTR || g183_sig != SIGUSR1) return fail(330);
  if (timer_delete(tid) != 0) return fail(331);

  /* Item 250: more than 8 queued values on one RT signal; >4 timers;
   * RLIMIT_SIGPENDING blocks further queue/create with EAGAIN. */
  {
    struct rlimit old_sp;
    struct rlimit low_sp;
    timer_t extra[8];
    int nextra = 0;
    int qi;
    if (sigprocmask(SIG_BLOCK, &rt, NULL) != 0) return fail(360);
    for (qi = 0; qi < 32; qi++) {
      val.sival_int = 1000 + qi;
      if (sigqueue(getpid(), SIGRTMIN, val) != 0) return fail(361);
    }
    for (qi = 0; qi < 32; qi++) {
      memset(&info, 0, sizeof(info));
      if (sigtimedwait(&rt, &info, &zero) != SIGRTMIN ||
          info.si_value != 1000 + qi) {
        return fail(362);
      }
    }
    if (sigtimedwait(&rt, &info, &zero) != -1 || errno != EAGAIN) {
      return fail(363);
    }
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_NONE;
    for (nextra = 0; nextra < 8; nextra++) {
      if (timer_create(CLOCK_MONOTONIC, &sev, &extra[nextra]) != 0) {
        return fail(364);
      }
    }
    for (qi = 0; qi < nextra; qi++) {
      if (timer_delete(extra[qi]) != 0) return fail(365);
    }
    if (getrlimit(RLIMIT_SIGPENDING, &old_sp) != 0) return fail(366);
    low_sp = old_sp;
    low_sp.rlim_cur = 0;
    if (setrlimit(RLIMIT_SIGPENDING, &low_sp) != 0) return fail(367);
    errno = 0;
    val.sival_int = 1;
    if (sigqueue(getpid(), SIGRTMIN, val) != -1 || errno != EAGAIN) {
      setrlimit(RLIMIT_SIGPENDING, &old_sp);
      return fail(368);
    }
    errno = 0;
    if (timer_create(CLOCK_MONOTONIC, &sev, &tid) != -1 || errno != EAGAIN) {
      if (errno != EAGAIN) (void)timer_delete(tid);
      setrlimit(RLIMIT_SIGPENDING, &old_sp);
      return fail(369);
    }
    if (setrlimit(RLIMIT_SIGPENDING, &old_sp) != 0) return fail(370);
    if (sigprocmask(SIG_UNBLOCK, &rt, NULL) != 0) return fail(371);
  }

  pid_t child = fork();
  if (child < 0) return fail(332);
  if (child == 0) {
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    signal(SIGSEGV, on_183_segv);
    volatile int* bad = (volatile int*)(uintptr_t)0x1000;
    *bad = 1;
    _exit(3);
  }
  int st = 0;
  if (waitpid(child, &st, 0) != child || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    return fail(333);
  }
  child = fork();
  if (child < 0) return fail(334);
  if (child == 0) {
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    signal(SIGSEGV, SIG_DFL);
    volatile int* bad = (volatile int*)(uintptr_t)0x1000;
    *bad = 1;
    _exit(3);
  }
  st = 0;
  if (waitpid(child, &st, 0) != child || !WIFSIGNALED(st) ||
      WTERMSIG(st) != SIGSEGV) {
    return fail(335);
  }

  char saved[80];
  int saved_n = -1;
  int sfd = open("/etc/localtime", O_RDONLY);
  if (sfd >= 0) {
    saved_n = (int)read(sfd, saved, sizeof(saved));
    close(sfd);
  }
  int zfd = open("/etc/localtime", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (zfd < 0) return fail(336);
  const char* zone = "America/Los_Angeles\n";
  if (write(zfd, zone, strlen(zone)) != (ssize_t)strlen(zone)) {
    close(zfd);
    return fail(337);
  }
  close(zfd);
  time_t summer = 1751328000;
  time_t winter = 1735689600;
  struct tm broken;
  if (localtime_r(&summer, &broken) == NULL || broken.tm_year != 125 ||
      broken.tm_mon != 5 || broken.tm_mday != 30 || broken.tm_hour != 17 ||
      broken.tm_isdst != 1 || broken.tm_gmtoff != -25200) {
    return fail(338);
  }
  if (localtime_r(&winter, &broken) == NULL || broken.tm_year != 124 ||
      broken.tm_mon != 11 || broken.tm_mday != 31 || broken.tm_hour != 16 ||
      broken.tm_isdst != 0 || broken.tm_gmtoff != -28800) {
    return fail(339);
  }
  if (saved_n >= 0) {
    zfd = open("/etc/localtime", O_WRONLY | O_TRUNC);
    if (zfd >= 0) {
      (void)write(zfd, saved, (size_t)saved_n);
      close(zfd);
    }
  } else {
    unlink("/etc/localtime");
  }
  if (localtime_r(&summer, &broken) == NULL || broken.tm_hour != 0 ||
      broken.tm_mday != 1 || broken.tm_gmtoff != 0) {
    return fail(340);
  }

  /* ITIMER_VIRTUAL fires after enough user (EL0) CPU time. */
  if (signal(SIGVTALRM, on_183) == SIG_ERR) return fail(367);
  g183_sig = 0;
  memset(&it, 0, sizeof(it));
  it.it_value.tv_usec = 40000; /* 40 ms of user CPU */
  if (setitimer(ITIMER_VIRTUAL, &it, NULL) != 0) return fail(368);
  if (burn_until_signal(&g183_sig, SIGVTALRM, 5) != 0) return fail(369);
  memset(&it, 0, sizeof(it));
  if (setitimer(ITIMER_VIRTUAL, &it, NULL) != 0) return fail(370); /* disarm */

  /* ITIMER_PROF fires after enough user + system CPU time. */
  if (signal(SIGPROF, on_183) == SIG_ERR) return fail(371);
  g183_sig = 0;
  memset(&it, 0, sizeof(it));
  it.it_value.tv_usec = 40000;
  if (setitimer(ITIMER_PROF, &it, NULL) != 0) return fail(372);
  if (burn_until_signal(&g183_sig, SIGPROF, 5) != 0) return fail(373);
  memset(&it, 0, sizeof(it));
  if (setitimer(ITIMER_PROF, &it, NULL) != 0) return fail(374); /* disarm */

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

static volatile int g_mq_note;

static void on_mq_note(int sig) {
  (void)sig;
  g_mq_note = 1;
}

struct SemWaitArg {
  sem_t* sem;
  volatile int ready;
  int rc;
};

static void* sem_wait_thread(void* arg) {
  struct SemWaitArg* w = (struct SemWaitArg*)arg;
  struct timespec dl;
  w->ready = 1;
  if (clock_gettime(CLOCK_REALTIME, &dl) != 0) {
    w->rc = -1;
    return NULL;
  }
  add_ms(&dl, 1000);
  w->rc = sem_timedwait(w->sem, &dl);
  return NULL;
}

static int check_regex(void) {
  regex_t re;
  regmatch_t m[3];
  int rc = regcomp(&re, "a[0-9]+", REG_EXTENDED);
  if (rc != 0) return fail(190);
  rc = regexec(&re, "xxa42yy", 1, m, 0);
  if (rc != 0 || m[0].rm_so != 2 || m[0].rm_eo != 5) {
    regfree(&re);
    return fail(190);
  }
  regfree(&re);
  rc = regcomp(&re, "^(ab)+$", REG_EXTENDED);
  if (rc != 0 || re.re_nsub != 1) {
    regfree(&re);
    return fail(190);
  }
  rc = regexec(&re, "abab", 2, m, 0);
  if (rc != 0 || m[0].rm_so != 0 || m[0].rm_eo != 4 || m[1].rm_so != 2 || m[1].rm_eo != 4) {
    regfree(&re);
    return fail(190);
  }
  if (regexec(&re, "abx", 2, m, 0) != REG_NOMATCH) {
    regfree(&re);
    return fail(190);
  }
  regfree(&re);
  rc = regcomp(&re, "a\\(b\\)*", 0);
  if (rc != 0 || re.re_nsub != 1) {
    regfree(&re);
    return fail(190);
  }
  rc = regexec(&re, "abb", 2, m, 0);
  if (rc != 0 || m[0].rm_so != 0 || m[0].rm_eo != 3 || m[1].rm_so != 2 || m[1].rm_eo != 3) {
    regfree(&re);
    return fail(190);
  }
  regfree(&re);
  if (regcomp(&re, "[a", REG_EXTENDED) != REG_EBRACK) return fail(190);
  if (regcomp(&re, "(a", REG_EXTENDED) != REG_EPAREN) return fail(190);
  rc = regcomp(&re, "A+", REG_EXTENDED | REG_ICASE);
  if (rc != 0) return fail(190);
  rc = regexec(&re, "xxAaay", 1, m, 0);
  if (rc != 0 || m[0].rm_so != 2 || m[0].rm_eo != 5) {
    regfree(&re);
    return fail(190);
  }
  regfree(&re);
  rc = regcomp(&re, "a.*c", REG_EXTENDED);
  if (rc != 0) return fail(190);
  rc = regexec(&re, "zzabxcQQ", 1, m, 0);
  if (rc != 0 || m[0].rm_so != 2 || m[0].rm_eo != 6) {
    regfree(&re);
    return fail(190);
  }
  regfree(&re);
  rc = regcomp(&re, "^b", REG_EXTENDED | REG_NEWLINE);
  if (rc != 0) return fail(190);
  rc = regexec(&re, "a\nb", 1, m, 0);
  if (rc != 0 || m[0].rm_so != 2 || m[0].rm_eo != 3) {
    regfree(&re);
    return fail(190);
  }
  regfree(&re);
  rc = regcomp(&re, "\\(ab\\)\\1", 0);
  if (rc != 0) return fail(444);
  rc = regexec(&re, "xxababyy", 2, m, 0);
  if (rc != 0 || m[0].rm_so != 2 || m[0].rm_eo != 6 || m[1].rm_so != 2 ||
      m[1].rm_eo != 4) {
    regfree(&re);
    return fail(444);
  }
  if (regexec(&re, "abac", 2, m, 0) != REG_NOMATCH) {
    regfree(&re);
    return fail(444);
  }
  regfree(&re);
  if (regcomp(&re, "\\1", 0) != REG_ESUBREG) return fail(444);
  if (regcomp(&re, "\\(a\\)\\2", 0) != REG_ESUBREG) return fail(444);
  rc = regcomp(&re, "(ab)\\1", REG_EXTENDED);
  if (rc != 0) return fail(444);
  if (regexec(&re, "abab", 2, m, 0) != 0 || m[1].rm_so != 0 || m[1].rm_eo != 2) {
    regfree(&re);
    return fail(444);
  }
  regfree(&re);
  rc = regcomp(&re, "(Ab)\\1", REG_EXTENDED | REG_ICASE);
  if (rc != 0) return fail(444);
  if (regexec(&re, "abAB", 1, m, 0) != 0 || m[0].rm_so != 0 || m[0].rm_eo != 4) {
    regfree(&re);
    return fail(444);
  }
  if (regexec(&re, "ABAB", 1, m, 0) != 0 || m[0].rm_so != 0 || m[0].rm_eo != 4) {
    regfree(&re);
    return fail(444);
  }
  if (regexec(&re, "ABcb", 1, m, 0) != REG_NOMATCH) {
    regfree(&re);
    return fail(444);
  }
  regfree(&re);
  rc = regcomp(&re, "[[:digit:]]+", REG_EXTENDED);
  if (rc != 0) return fail(445);
  rc = regexec(&re, "ab42cd", 1, m, 0);
  if (rc != 0 || m[0].rm_so != 2 || m[0].rm_eo != 4) {
    regfree(&re);
    return fail(445);
  }
  regfree(&re);
  if (regcomp(&re, "[[:nope:]]", REG_EXTENDED) != REG_ECTYPE) return fail(445);
  if (regcomp(&re, "[[.ch.]]", REG_EXTENDED) != REG_ECOLLATE) return fail(445);
  return 0;
}

static int check_locale(void) {
  char* p = setlocale(LC_ALL, "en_US.UTF-8");
  struct lconv* lc;
  if (p == NULL || strcmp(p, "en_US.UTF-8") != 0) return fail(191);
  p = setlocale(LC_CTYPE, NULL);
  if (p == NULL || strcmp(p, "en_US.UTF-8") != 0) return fail(191);
  if (setlocale(LC_ALL, "fr_FR") != NULL) return fail(191);
  p = setlocale(LC_ALL, NULL);
  if (p == NULL || strcmp(p, "en_US.UTF-8") != 0) return fail(191);
  lc = localeconv();
  if (lc == NULL || strcmp(lc->thousands_sep, ",") != 0 ||
      strcmp(lc->currency_symbol, "$") != 0 || lc->frac_digits != 2) {
    return fail(446);
  }
  if (setlocale(LC_ALL, "C") == NULL) return fail(191);
  lc = localeconv();
  if (lc == NULL || strcmp(lc->thousands_sep, "") != 0) return fail(446);
  return 0;
}

static int check_catalog(void) {
  const char* path = "/tmp/daveos_msg.cat";
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  nl_catd cat;
  char* got;
  if (fd < 0) return fail(447);
  if (write(fd, "1 1 hello\n1 2 world\n2 1 other\n", 29) != 29) {
    close(fd);
    return fail(447);
  }
  close(fd);
  cat = catopen(path, 0);
  if (cat == (nl_catd)-1) return fail(447);
  got = catgets(cat, 1, 1, "def");
  if (strcmp(got, "hello") != 0) {
    catclose(cat);
    return fail(447);
  }
  got = catgets(cat, 1, 9, "missing");
  if (strcmp(got, "missing") != 0) {
    catclose(cat);
    return fail(447);
  }
  got = catgets(cat, 2, 1, "def");
  if (strcmp(got, "other") != 0) {
    catclose(cat);
    return fail(447);
  }
  if (catclose(cat) != 0) return fail(447);
  unlink(path);
  return 0;
}

static int check_wchar_scan(void) {
  int n = 0;
  wchar_t word[16];
  wchar_t ch = 0;
  if (swscanf(L"42 hello X", L"%d %ls %lc", &n, word, &ch) != 3) return fail(448);
  if (n != 42 || wcscmp(word, L"hello") != 0 || ch != L'X') return fail(448);
  return 0;
}

static int check_iconv(void) {
  iconv_t cd = iconv_open("ISO-8859-1", "UTF-8");
  char in[4];
  char out[4];
  char* ip;
  char* op;
  size_t il;
  size_t ol;
  size_t n;
  if (cd == (iconv_t)-1) return fail(192);
  in[0] = (char)0xC3;
  in[1] = (char)0xA9;
  ip = in;
  op = out;
  il = 2;
  ol = 4;
  n = iconv(cd, &ip, &il, &op, &ol);
  if (n != 0 || il != 0 || (unsigned char)out[0] != 0xE9) {
    iconv_close(cd);
    return fail(192);
  }
  iconv_close(cd);
  cd = iconv_open("UTF-8", "LATIN1");
  if (cd == (iconv_t)-1) return fail(192);
  in[0] = (char)0xE9;
  ip = in;
  op = out;
  il = 1;
  ol = 4;
  n = iconv(cd, &ip, &il, &op, &ol);
  if (n != 0 || (unsigned char)out[0] != 0xC3 || (unsigned char)out[1] != 0xA9) {
    iconv_close(cd);
    return fail(192);
  }
  iconv_close(cd);
  cd = iconv_open("ASCII", "LATIN1");
  if (cd == (iconv_t)-1) return fail(192);
  in[0] = (char)0x80;
  ip = in;
  op = out;
  il = 1;
  ol = 4;
  n = iconv(cd, &ip, &il, &op, &ol);
  if (n != (size_t)-1 || errno != EILSEQ) {
    iconv_close(cd);
    return fail(192);
  }
  iconv_close(cd);
  if (iconv_open("NO-SUCH", "UTF-8") != (iconv_t)-1) return fail(192);
  cd = iconv_open("UTF-8", "CP1252");
  if (cd == (iconv_t)-1) return fail(449);
  in[0] = (char)0x80; /* euro in CP1252 */
  ip = in;
  op = out;
  il = 1;
  ol = 4;
  n = iconv(cd, &ip, &il, &op, &ol);
  if (n != 0 || (unsigned char)out[0] != 0xE2 || (unsigned char)out[1] != 0x82 ||
      (unsigned char)out[2] != 0xAC) {
    iconv_close(cd);
    return fail(449);
  }
  iconv_close(cd);
  cd = iconv_open("ISO-8859-15", "UTF-8");
  if (cd == (iconv_t)-1) return fail(449);
  in[0] = (char)0xE2;
  in[1] = (char)0x82;
  in[2] = (char)0xAC;
  ip = in;
  op = out;
  il = 3;
  ol = 4;
  n = iconv(cd, &ip, &il, &op, &ol);
  if (n != 0 || (unsigned char)out[0] != 0xA4) {
    iconv_close(cd);
    return fail(449);
  }
  iconv_close(cd);
  return 0;
}

static void cleanup_glob173(void) {
  unlink("/tmp/glob173/a");
  unlink("/tmp/glob173/b");
  unlink("/tmp/glob173/.c");
  rmdir("/tmp/glob173/d");
  rmdir("/tmp/glob173");
}

static int check_glob(void) {
  int fd;
  glob_t g;
  int rc;
  int bad = 0;
  if (mkdir("/tmp/glob173", 0755) != 0 && errno != EEXIST) return fail(193);
  if (mkdir("/tmp/glob173/d", 0755) != 0 && errno != EEXIST) {
    cleanup_glob173();
    return fail(193);
  }
  fd = open("/tmp/glob173/a", O_CREAT | O_TRUNC | O_WRONLY, 0644);
  if (fd < 0) {
    cleanup_glob173();
    return fail(193);
  }
  close(fd);
  fd = open("/tmp/glob173/b", O_CREAT | O_TRUNC | O_WRONLY, 0644);
  if (fd < 0) {
    cleanup_glob173();
    return fail(193);
  }
  close(fd);
  fd = open("/tmp/glob173/.c", O_CREAT | O_TRUNC | O_WRONLY, 0644);
  if (fd < 0) {
    cleanup_glob173();
    return fail(193);
  }
  close(fd);
  memset(&g, 0, sizeof g);
  rc = glob("/tmp/glob173/*", GLOB_MARK, NULL, &g);
  if (rc != 0 || g.gl_pathc != 3) bad = 1;
  else if (strcmp(g.gl_pathv[0], "/tmp/glob173/a") != 0) bad = 1;
  else if (strcmp(g.gl_pathv[1], "/tmp/glob173/b") != 0) bad = 1;
  else if (strcmp(g.gl_pathv[2], "/tmp/glob173/d/") != 0) bad = 1;
  globfree(&g);
  memset(&g, 0, sizeof g);
  rc = glob("/tmp/glob173/nope", 0, NULL, &g);
  if (rc != GLOB_NOMATCH) bad = 1;
  globfree(&g);
  memset(&g, 0, sizeof g);
  rc = glob("/tmp/glob173/nope", GLOB_NOCHECK, NULL, &g);
  if (rc != 0 || g.gl_pathc != 1 || strcmp(g.gl_pathv[0], "/tmp/glob173/nope") != 0) bad = 1;
  globfree(&g);
  cleanup_glob173();
  if (bad) return fail(193);
  return 0;
}

static int check_173(void) {
  int step = check_regex();
  if (step != 0) return step;
  step = check_locale();
  if (step != 0) return step;
  step = check_catalog();
  if (step != 0) return step;
  step = check_wchar_scan();
  if (step != 0) return step;
  step = check_iconv();
  if (step != 0) return step;
  return check_glob();
}

static volatile int g_sigio;

static void on_sigio(int sig) {
  (void)sig;
  g_sigio = 1;
}

static int check_sigio(void) {
  int p[2];
  struct sigaction sa;
  char b = 'x';
  g_sigio = 0;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_sigio;
  if (sigaction(SIGIO, &sa, NULL) != 0) return fail(450);
  if (pipe(p) != 0) return fail(450);
  if (fcntl(p[0], F_SETOWN, (int)getpid()) != 0) {
    close(p[0]);
    close(p[1]);
    return fail(450);
  }
  if (fcntl(p[0], F_GETSIG, 0) != 0) {
    close(p[0]);
    close(p[1]);
    return fail(450);
  }
  if (fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL, 0) | O_ASYNC) != 0) {
    close(p[0]);
    close(p[1]);
    return fail(450);
  }
  if (write(p[1], &b, 1) != 1) {
    close(p[0]);
    close(p[1]);
    return fail(450);
  }
  for (int i = 0; i < 100000 && g_sigio == 0; i++) {
    thrd_yield();
  }
  close(p[0]);
  close(p[1]);
  sa.sa_handler = SIG_DFL;
  (void)sigaction(SIGIO, &sa, NULL);
  if (g_sigio == 0) return fail(450);
  return 0;
}

static int check_pidfd_getfd(void) {
  int p[2];
  int pfd = -1;
  int borrowed = -1;
  int read_fd;
  char c = 0;
  pid_t child;
  if (pipe(p) != 0) return fail(451);
  read_fd = p[0];
  child = fork();
  if (child < 0) {
    close(p[0]);
    close(p[1]);
    return fail(451);
  }
  if (child == 0) {
    /* Keep both ends open so the parent can borrow the read end. */
    for (;;) pause();
  }
  close(p[0]); /* parent drops its read end; child still holds read_fd */
  pfd = pidfd_open((int)child, 0);
  if (pfd < 0) {
    close(p[1]);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(451);
  }
  borrowed = pidfd_getfd(pfd, read_fd, 0);
  if (borrowed < 0) {
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(451);
  }
  if (fcntl(borrowed, F_GETFD) != FD_CLOEXEC) {
    close(borrowed);
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(451);
  }
  if (write(p[1], "x", 1) != 1 || read(borrowed, &c, 1) != 1 || c != 'x') {
    close(borrowed);
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(451);
  }
  close(borrowed);
  close(p[1]);
  close(pfd);
  (void)kill(child, SIGKILL);
  if (waitpid(child, NULL, 0) != child) return fail(451);
  if (pidfd_getfd(-1, 0, 0) != -1) {
    if (errno != EINVAL && errno != EBADF) return fail(451);
  }
  return 0;
}

static int check_pidfd_getfds(void) {
  int p[2];
  int pfd = -1;
  int batch[2];
  int bad[2];
  char c = 0;
  pid_t child;
  if (pipe(p) != 0) return fail(452);
  child = fork();
  if (child < 0) {
    close(p[0]);
    close(p[1]);
    return fail(452);
  }
  if (child == 0) {
    for (;;) pause();
  }
  close(p[0]);
  pfd = pidfd_open((int)child, 0);
  if (pfd < 0) {
    close(p[1]);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(452);
  }
  batch[0] = p[0];
  batch[1] = p[1];
  if (pidfd_getfds(pfd, batch, 2, 0) != 0) {
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(452);
  }
  if (fcntl(batch[0], F_GETFD) != FD_CLOEXEC ||
      fcntl(batch[1], F_GETFD) != FD_CLOEXEC) {
    close(batch[0]);
    close(batch[1]);
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(452);
  }
  if (write(batch[1], "z", 1) != 1 || read(batch[0], &c, 1) != 1 || c != 'z') {
    close(batch[0]);
    close(batch[1]);
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(452);
  }
  close(batch[0]);
  close(batch[1]);
  bad[0] = p[0];
  bad[1] = 99999;
  if (pidfd_getfds(pfd, bad, 2, 0) == 0 || bad[0] != p[0] || bad[1] != 99999) {
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(452);
  }
  if (pidfd_getfds(pfd, bad, 1, 1) == 0 || bad[0] != p[0]) {
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(452);
  }
  if (pidfd_getfds(pfd, NULL, 0, 0) != 0) {
    close(p[1]);
    close(pfd);
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    return fail(452);
  }
  close(p[1]);
  close(pfd);
  (void)kill(child, SIGKILL);
  if (waitpid(child, NULL, 0) != child) return fail(452);
  return 0;
}

static int g_mq_thr;
static int g_mq_timer;
static volatile sig_atomic_t g_mq_sigsys;

static void on_mq_thr(union sigval value) {
  __atomic_store_n(&g_mq_thr, value.sival_int, __ATOMIC_RELEASE);
}

static void on_mq_timer(union sigval value) {
  __atomic_store_n(&g_mq_timer, value.sival_int, __ATOMIC_RELEASE);
}

static void on_mq_sigsys(int sig) { g_mq_sigsys = sig; }

/* Neither SIGEV_THREAD waiter may consume the other's notification, or
 * block/replace SIGSYS on the registering thread. */
static int check_mq(void) {
  struct sigaction sa = {0}, old;
  struct sigevent sev = {0};
  struct itimerspec ts = {0};
  struct timespec pause_ts = {0, 10000000};
  sigset_t mask, inherited;
  timer_t timer;
  int timer_created = 0;
  int ok = 0;
  const char* step = "mq_notify";
  mqd_t mq = mq_open("/mq186", O_RDWR | O_CREAT | O_EXCL, 0644, NULL);
  if (mq < 0) return fail(366);
  mq_unlink("/mq186");
  sa.sa_handler = on_mq_sigsys;
  if (sigaction(SIGSYS, &sa, &old) != 0) {
    mq_close(mq);
    return fail(366);
  }
  // The parent may have blocked signals before exec. Establish the state
  // under test before either registration, then check it stayed unchanged.
  sigemptyset(&mask);
  sigaddset(&mask, SIGSYS);
  if (pthread_sigmask(SIG_UNBLOCK, &mask, &inherited) != 0) {
    sigaction(SIGSYS, &old, NULL);
    mq_close(mq);
    return fail(366);
  }
  g_mq_sigsys = 0;
  __atomic_store_n(&g_mq_thr, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_mq_timer, 0, __ATOMIC_RELAXED);
  sev.sigev_notify = SIGEV_THREAD;
  sev.sigev_value.sival_int = 186;
  sev.sigev_notify_function = on_mq_thr;
  if (mq_notify(mq, &sev) != 0) goto out;
  step = "timer_create";
  sev.sigev_value.sival_int = 183;
  sev.sigev_notify_function = on_mq_timer;
  if (timer_create(CLOCK_MONOTONIC, &sev, &timer) != 0) goto out;
  timer_created = 1;
  ts.it_value.tv_nsec = 20000000;
  step = "mask";
  if (pthread_sigmask(SIG_SETMASK, NULL, &mask) != 0 ||
      sigismember(&mask, SIGSYS) != 0) goto out;
  step = "SIGSYS";
  if (pthread_kill(pthread_self(), SIGSYS) != 0 || g_mq_sigsys != SIGSYS) goto out;
  step = "timer_settime";
  if (timer_settime(timer, 0, &ts, NULL) != 0) goto out;
  step = "mq_send";
  if (mq_send(mq, "z", 1, 0) != 0) goto out;
  step = "callbacks";
  for (int i = 0; i < 200; ++i) {
    if (__atomic_load_n(&g_mq_thr, __ATOMIC_ACQUIRE) == 186 &&
        __atomic_load_n(&g_mq_timer, __ATOMIC_ACQUIRE) == 183) {
      ok = 1;
      break;
    }
    nanosleep(&pause_ts, NULL);
  }
out:
  if (!ok) fprintf(stderr, "MQ/SIGSYS failed at %s (errno %d)\n", step, errno);
  if (timer_created) timer_delete(timer);
  mq_close(mq);
  if (pthread_sigmask(SIG_SETMASK, &inherited, NULL) != 0) ok = 0;
  if (sigaction(SIGSYS, &old, NULL) != 0) ok = 0;
  return ok ? 0 : fail(366);
}

static int save_file(const char* path, char* buf, int cap, int* nout) {
  int fd = open(path, O_RDONLY);
  int n = 0;
  *nout = -1;
  if (fd < 0) return 0;
  while (n < cap) {
    int r = (int)read(fd, buf + n, (size_t)(cap - n));
    if (r < 0) {
      close(fd);
      return -1;
    }
    if (r == 0) break;
    n += r;
  }
  close(fd);
  *nout = n;
  return 0;
}

static void restore_file(const char* path, const char* buf, int n) {
  int fd;
  if (n < 0) {
    unlink(path);
    return;
  }
  fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return;
  if (n > 0) (void)write(fd, buf, (size_t)n);
  close(fd);
}

static void dns186_child(int ready) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in me;
  unsigned char req[512];
  unsigned char resp[512];
  memset(&me, 0, sizeof(me));
  me.sin_family = AF_INET;
  me.sin_port = htons(53);
  me.sin_addr.s_addr = htonl(0x7f000001);
  if (s < 0 || bind(s, (struct sockaddr*)&me, sizeof(me)) != 0) _exit(1);
  if (write(ready, "1", 1) != 1) _exit(1);
  close(ready);
  for (;;) {
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    int n = (int)recvfrom(s, req, sizeof(req), 0, (struct sockaddr*)&from, &flen);
    int qend;
    int hit;
    int i;
    if (n < 12) continue;
    qend = 12;
    while (qend < n && req[qend] != 0) {
      if ((req[qend] & 0xc0) == 0xc0) {
        qend += 2;
        break;
      }
      qend += 1 + req[qend];
    }
    if (qend < n && req[qend] == 0) qend++;
    qend += 4;
    if (qend > n || qend > 400) continue;
    hit = 0;
    for (i = 0; i + 6 < n; i++) {
      if (memcmp(req + i, "dns186", 6) == 0) hit = 1;
    }
    memcpy(resp, req, (size_t)qend);
    resp[2] = 0x81;
    resp[3] = 0x80;
    resp[6] = 0;
    resp[7] = 0;
    if (!hit) {
      resp[3] = 0x83;
      (void)sendto(s, resp, (size_t)qend, 0, (struct sockaddr*)&from, flen);
      continue;
    }
    resp[7] = 1;
    resp[qend] = 0xc0;
    resp[qend + 1] = 0x0c;
    resp[qend + 2] = 0;
    resp[qend + 3] = 1;
    resp[qend + 4] = 0;
    resp[qend + 5] = 1;
    memset(resp + qend + 6, 0, 4);
    resp[qend + 10] = 0;
    resp[qend + 11] = 4;
    resp[qend + 12] = 192;
    resp[qend + 13] = 0;
    resp[qend + 14] = 2;
    resp[qend + 15] = 86;
    (void)sendto(s, resp, (size_t)(qend + 16), 0, (struct sockaddr*)&from, flen);
  }
}

static int check_186(void) {
  char name[IF_NAMESIZE];
  struct ifaddrs* list = NULL;
  struct ifaddrs* it;
  int saw_lo = 0;
  int saw_v4 = 0;
  int saw_v6 = 0;
  unsigned lo;
  char hosts_save[2048];
  char resolv_save[2048];
  int hosts_n = -1;
  int resolv_n = -1;
  int ready[2] = {-1, -1};
  int kid = -1;
  int rc = 0;
  const char hosts[] = "192.0.2.9 testhost.example\n";
  const char resolv[] = "nameserver 127.0.0.1\n";
  struct addrinfo* res = NULL;
  int fd;

  lo = if_nametoindex("lo");
  if (lo == 0 || if_indextoname(lo, name) == NULL || strcmp(name, "lo") != 0) {
    return fail(360);
  }
  if (getifaddrs(&list) != 0) return fail(360);
  for (it = list; it != NULL; it = it->ifa_next) {
    if (it->ifa_name == NULL || strcmp(it->ifa_name, "lo") != 0) continue;
    saw_lo = 1;
    if ((it->ifa_flags & IFF_LOOPBACK) == 0 || (it->ifa_flags & IFF_UP) == 0) {
      freeifaddrs(list);
      return fail(360);
    }
    if (it->ifa_addr != NULL && it->ifa_addr->sa_family == AF_INET) {
      struct sockaddr_in* in = (struct sockaddr_in*)it->ifa_addr;
      if (ntohl(in->sin_addr.s_addr) == 0x7f000001) saw_v4 = 1;
    }
    if (it->ifa_addr != NULL && it->ifa_addr->sa_family == AF_INET6) {
      struct sockaddr_in6* in = (struct sockaddr_in6*)it->ifa_addr;
      if (in->sin6_addr.s6_addr[15] == 1) saw_v6 = 1;
    }
  }
  freeifaddrs(list);
  if (!saw_lo || !saw_v4 || !saw_v6) return fail(360);

  if (save_file("/etc/hosts", hosts_save, (int)sizeof(hosts_save), &hosts_n) != 0) {
    return fail(361);
  }
  fd = open("/etc/hosts", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0 || write(fd, hosts, sizeof(hosts) - 1) != (ssize_t)(sizeof(hosts) - 1)) {
    if (fd >= 0) close(fd);
    restore_file("/etc/hosts", hosts_save, hosts_n);
    return fail(361);
  }
  close(fd);
  if (getaddrinfo("testhost.example", NULL, NULL, &res) != 0 || res == NULL ||
      res->ai_family != AF_INET) {
    freeaddrinfo(res);
    restore_file("/etc/hosts", hosts_save, hosts_n);
    return fail(361);
  }
  {
    struct sockaddr_in* in = (struct sockaddr_in*)res->ai_addr;
    if (ntohl(in->sin_addr.s_addr) != 0xc0000209) {
      freeaddrinfo(res);
      restore_file("/etc/hosts", hosts_save, hosts_n);
      return fail(361);
    }
  }
  freeaddrinfo(res);
  res = NULL;

  if (save_file("/etc/resolv.conf", resolv_save, (int)sizeof(resolv_save),
                &resolv_n) != 0 ||
      pipe(ready) != 0) {
    restore_file("/etc/hosts", hosts_save, hosts_n);
    return fail(362);
  }
  kid = fork();
  if (kid < 0) {
    close(ready[0]);
    close(ready[1]);
    restore_file("/etc/hosts", hosts_save, hosts_n);
    restore_file("/etc/resolv.conf", resolv_save, resolv_n);
    return fail(362);
  }
  if (kid == 0) {
    close(ready[0]);
    dns186_child(ready[1]);
  }
  close(ready[1]);
  {
    char go = 0;
    if (read(ready[0], &go, 1) != 1) {
      rc = fail(362);
      goto out;
    }
  }
  close(ready[0]);
  ready[0] = -1;
  fd = open("/etc/resolv.conf", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0 || write(fd, resolv, sizeof(resolv) - 1) != (ssize_t)(sizeof(resolv) - 1)) {
    if (fd >= 0) close(fd);
    rc = fail(362);
    goto out;
  }
  close(fd);
  if (getaddrinfo("dns186.example", NULL, NULL, &res) != 0 || res == NULL ||
      res->ai_family != AF_INET) {
    freeaddrinfo(res);
    res = NULL;
    rc = fail(362);
    goto out;
  }
  {
    struct sockaddr_in* in = (struct sockaddr_in*)res->ai_addr;
    if (ntohl(in->sin_addr.s_addr) != 0xc0000256) {
      freeaddrinfo(res);
      res = NULL;
      rc = fail(362);
      goto out;
    }
  }
  freeaddrinfo(res);
  res = NULL;
  if (getaddrinfo("no.such.host", NULL, NULL, &res) != EAI_NONAME) {
    freeaddrinfo(res);
    res = NULL;
    rc = fail(362);
    goto out;
  }

  {
    int u = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 me;
    unsigned char big[2000];
    unsigned char got[2000];
    socklen_t melen;
    int i;
    memset(&me, 0, sizeof(me));
    me.sin6_family = AF_INET6;
    inet_pton(AF_INET6, "::1", &me.sin6_addr);
    for (i = 0; i < (int)sizeof(big); i++) big[i] = (unsigned char)(i * 3 + 1);
    if (u < 0 || bind(u, (struct sockaddr*)&me, sizeof(me)) != 0) {
      if (u >= 0) close(u);
      rc = fail(363);
      goto out;
    }
    melen = sizeof(me);
    if (getsockname(u, (struct sockaddr*)&me, &melen) != 0 ||
        sendto(u, big, sizeof(big), 0, (struct sockaddr*)&me, sizeof(me)) !=
            (ssize_t)sizeof(big) ||
        recvfrom(u, got, sizeof(got), 0, NULL, NULL) != (ssize_t)sizeof(got) ||
        memcmp(big, got, sizeof(big)) != 0) {
      close(u);
      rc = fail(363);
      goto out;
    }
    close(u);
  }

  {
    int v4 = socket(AF_INET, SOCK_DGRAM, 0);
    int v6 = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    struct sockaddr_in6 b;
    struct sockaddr_in6 mapped;
    char byte = 0;
    socklen_t alen = sizeof(a);
    socklen_t blen = sizeof(b);
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&mapped, 0, sizeof(mapped));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7f000001);
    b.sin6_family = AF_INET6;
    mapped.sin6_family = AF_INET6;
    inet_pton(AF_INET6, "::ffff:127.0.0.1", &mapped.sin6_addr);
    if (v4 < 0 || v6 < 0 || bind(v4, (struct sockaddr*)&a, sizeof(a)) != 0 ||
        bind(v6, (struct sockaddr*)&b, sizeof(b)) != 0 ||
        getsockname(v4, (struct sockaddr*)&a, &alen) != 0 ||
        getsockname(v6, (struct sockaddr*)&b, &blen) != 0) {
      if (v4 >= 0) close(v4);
      if (v6 >= 0) close(v6);
      rc = fail(364);
      goto out;
    }
    mapped.sin6_port = a.sin_port;
    if (sendto(v6, "M", 1, 0, (struct sockaddr*)&mapped, sizeof(mapped)) != 1 ||
        recvfrom(v4, &byte, 1, 0, NULL, NULL) != 1 || byte != 'M') {
      close(v4);
      close(v6);
      rc = fail(364);
      goto out;
    }
    a.sin_port = b.sin6_port;
    byte = 0;
    if (sendto(v4, "N", 1, 0, (struct sockaddr*)&a, sizeof(a)) != 1) {
      close(v4);
      close(v6);
      rc = fail(364);
      goto out;
    }
    {
      struct sockaddr_in6 from;
      socklen_t flen = sizeof(from);
      memset(&from, 0, sizeof(from));
      if (recvfrom(v6, &byte, 1, 0, (struct sockaddr*)&from, &flen) != 1 ||
          byte != 'N' || from.sin6_addr.s6_addr[10] != 0xff ||
          from.sin6_addr.s6_addr[11] != 0xff ||
          from.sin6_addr.s6_addr[12] != 127) {
        close(v4);
        close(v6);
        rc = fail(364);
        goto out;
      }
    }
    close(v4);
    close(v6);
  }

  {
    int sv[2];
    char buf[8];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0 ||
        send(sv[0], "ab", 2, 0) != 2 || send(sv[0], "c", 1, 0) != 1 ||
        recv(sv[1], buf, sizeof(buf), 0) != 2 || memcmp(buf, "ab", 2) != 0 ||
        recv(sv[1], buf, sizeof(buf), 0) != 1 || buf[0] != 'c') {
      rc = fail(365);
      goto out;
    }
    close(sv[0]);
    close(sv[1]);
  }

  rc = check_mq();

out:
  if (res != NULL) freeaddrinfo(res);
  if (ready[0] >= 0) close(ready[0]);
  if (ready[1] >= 0) close(ready[1]);
  if (kid > 0) {
    kill(kid, SIGKILL);
    waitpid(kid, NULL, 0);
  }
  restore_file("/etc/hosts", hosts_save, hosts_n);
  restore_file("/etc/resolv.conf", resolv_save, resolv_n);
  return rc;
}

static int g_bar_serial;
static volatile int cxl_ready;
static volatile int cxl_go;
static volatile int cxl_lived;
static pthread_mutex_t cxl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cxl_cv = PTHREAD_COND_INITIALIZER;

static void* cancel_at_test(void* arg) {
  (void)arg;
  if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL) != 0) {
    return (void*)1;
  }
  if (pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL) != ENOTSUP) {
    return (void*)2;
  }
  cxl_ready = 1;
  while (cxl_go == 0) sched_yield();
  pthread_testcancel();
  cxl_lived = 1;
  if (pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL) != 0) {
    return (void*)3;
  }
  pthread_testcancel();
  return (void*)4;
}

static void* cancel_at_cond(void* arg) {
  (void)arg;
  if (pthread_mutex_lock(&cxl_mu) != 0) return (void*)1;
  cxl_ready = 2;
  (void)pthread_cond_wait(&cxl_cv, &cxl_mu);
  (void)pthread_mutex_unlock(&cxl_mu);
  return (void*)2;
}

static int cxl_pipe[2];

static void* cancel_at_read(void* arg) {
  (void)arg;
  char buf[1];
  cxl_ready = 3;
  (void)read(cxl_pipe[0], buf, 1);
  return (void*)2;
}

static void* cancel_at_sleep(void* arg) {
  (void)arg;
  struct timespec ts;
  ts.tv_sec = 30;
  ts.tv_nsec = 0;
  cxl_ready = 4;
  (void)nanosleep(&ts, NULL);
  return (void*)2;
}

static void* robust_hold(void* arg) {
  int held = pthread_mutex_lock((pthread_mutex_t*)arg);
  if (held != 0) return (void*)(intptr_t)held;
  return NULL;
}

static void* barrier_worker(void* arg) {
  int r = pthread_barrier_wait((pthread_barrier_t*)arg);
  if (r == PTHREAD_BARRIER_SERIAL_THREAD) {
    g_bar_serial = 1;
    return NULL;
  }
  if (r != 0) {
    return (void*)(intptr_t)r;
  }
  return NULL;
}

static int check_184(void) {
  struct sched_param sp;
  struct sched_param spawn_sp;
  int policy = -1;
  pthread_t self = pthread_self();
  pthread_spinlock_t spin;
  pthread_barrier_t barrier;
  pthread_t waiter;
  posix_spawnattr_t attr;
  char* argv[] = {"thread_demo", "spawn184", NULL};
  pid_t child = -1;
  int st = 0;
  int br;
  int serials;
  int serr;
  void* joined = (void*)1;

  sp.sched_priority = 1;
  if (pthread_setschedparam(self, SCHED_OTHER, &sp) != EINVAL) return fail(400);
  sp.sched_priority = 0;
  if (pthread_setschedparam(self, SCHED_OTHER, &sp) != 0) return fail(401);
  if (pthread_getschedparam(self, &policy, &sp) != 0 || policy != SCHED_OTHER ||
      sp.sched_priority != 0) {
    return fail(402);
  }

  if (pthread_spin_init(&spin, 99) != EINVAL) return fail(403);
  if (pthread_spin_init(&spin, PTHREAD_PROCESS_PRIVATE) != 0) return fail(403);
  if (pthread_spin_lock(&spin) != 0 || pthread_spin_trylock(&spin) != EBUSY ||
      pthread_spin_unlock(&spin) != 0) {
    return fail(404);
  }
  if (pthread_spin_trylock(&spin) != 0 || pthread_spin_unlock(&spin) != 0 ||
      pthread_spin_destroy(&spin) != 0) {
    return fail(405);
  }

  if (pthread_barrier_init(&barrier, NULL, 0) != EINVAL) return fail(406);
  if (pthread_barrier_init(&barrier, NULL, 2) != 0) return fail(406);
  g_bar_serial = 0;
  if (pthread_create(&waiter, NULL, barrier_worker, &barrier) != 0) {
    return fail(407);
  }
  br = pthread_barrier_wait(&barrier);
  if (pthread_join(waiter, &joined) != 0 || joined != NULL) return fail(407);
  if (br != 0 && br != PTHREAD_BARRIER_SERIAL_THREAD) return fail(408);
  serials = g_bar_serial + (br == PTHREAD_BARRIER_SERIAL_THREAD ? 1 : 0);
  if (serials != 1) return fail(408);
  if (pthread_barrier_destroy(&barrier) != 0) return fail(409);

  spawn_sp.sched_priority = 0;
  if (posix_spawnattr_init(&attr) != 0 ||
      posix_spawnattr_setflags(
          &attr, (short)(POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSCHEDULER |
                         POSIX_SPAWN_SETSCHEDPARAM)) != 0 ||
      posix_spawnattr_setpgroup(&attr, 0) != 0 ||
      posix_spawnattr_setschedpolicy(&attr, SCHED_OTHER) != 0 ||
      posix_spawnattr_setschedparam(&attr, &spawn_sp) != 0) {
    return fail(410);
  }
  serr = posix_spawn(&child, "/bin/demo/thread_demo", NULL, &attr, argv, environ);
  posix_spawnattr_destroy(&attr);
  if (serr != 0 || child <= 0) return fail(411);
  if (waitpid(child, &st, 0) != child || !WIFEXITED(st) ||
      WEXITSTATUS(st) != 0) {
    return fail(420 + (WIFEXITED(st) ? WEXITSTATUS(st) : 50));
  }
  return 0;
}

static int check_184b(void) {
  pthread_t worker;
  void* joined = (void*)1;
  int spins;
  pthread_mutexattr_t robust_attr;
  pthread_mutex_t rob_ok;
  pthread_mutex_t rob_bad;
  int rob_rc;
  int vfork_marker = 0;
  pid_t vpid;
  int vst = 0;

  cxl_ready = 0;
  cxl_go = 0;
  cxl_lived = 0;
  if (pthread_create(&worker, NULL, cancel_at_test, NULL) != 0) return fail(430);
  while (cxl_ready == 0) sched_yield();
  if (pthread_cancel(worker) != 0) return fail(431);
  cxl_go = 1;
  if (pthread_join(worker, &joined) != 0 || joined != PTHREAD_CANCELED ||
      cxl_lived != 1) {
    return fail(431);
  }

  cxl_ready = 0;
  if (pthread_create(&worker, NULL, cancel_at_cond, NULL) != 0) return fail(432);
  while (cxl_ready != 2) sched_yield();
  for (spins = 0; spins < 40; spins++) {
    int crc = pthread_cancel(worker);
    if (crc == ESRCH) break;
    if (crc != 0) return fail(433);
    sched_yield();
  }
  joined = (void*)1;
  if (pthread_join(worker, &joined) != 0 || joined != PTHREAD_CANCELED) {
    return fail(443);
  }

  if (pipe(cxl_pipe) != 0) return fail(444);
  cxl_ready = 0;
  if (pthread_create(&worker, NULL, cancel_at_read, NULL) != 0) {
    close(cxl_pipe[0]);
    close(cxl_pipe[1]);
    return fail(444);
  }
  while (cxl_ready != 3) sched_yield();
  for (spins = 0; spins < 40; spins++) {
    int crc = pthread_cancel(worker);
    if (crc == ESRCH) break;
    if (crc != 0) {
      close(cxl_pipe[0]);
      close(cxl_pipe[1]);
      return fail(445);
    }
    sched_yield();
  }
  joined = (void*)1;
  if (pthread_join(worker, &joined) != 0 || joined != PTHREAD_CANCELED) {
    close(cxl_pipe[0]);
    close(cxl_pipe[1]);
    return fail(445);
  }
  close(cxl_pipe[0]);
  close(cxl_pipe[1]);

  cxl_ready = 0;
  if (pthread_create(&worker, NULL, cancel_at_sleep, NULL) != 0) {
    return fail(446);
  }
  while (cxl_ready != 4) sched_yield();
  for (spins = 0; spins < 40; spins++) {
    int crc = pthread_cancel(worker);
    if (crc == ESRCH) break;
    if (crc != 0) return fail(446);
    sched_yield();
  }
  joined = (void*)1;
  if (pthread_join(worker, &joined) != 0 || joined != PTHREAD_CANCELED) {
    return fail(446);
  }

  if (pthread_mutexattr_init(&robust_attr) != 0 ||
      pthread_mutexattr_setrobust(&robust_attr, PTHREAD_MUTEX_ROBUST) != 0 ||
      pthread_mutex_init(&rob_ok, &robust_attr) != 0 ||
      pthread_mutex_init(&rob_bad, &robust_attr) != 0) {
    return fail(434);
  }
  if (pthread_create(&worker, NULL, robust_hold, &rob_ok) != 0) return fail(435);
  if (pthread_join(worker, &joined) != 0) return fail(435);
  rob_rc = pthread_mutex_lock(&rob_ok);
  if (rob_rc != EOWNERDEAD || pthread_mutex_consistent(&rob_ok) != 0 ||
      pthread_mutex_unlock(&rob_ok) != 0) {
    return fail(436);
  }
  if (pthread_mutex_lock(&rob_ok) != 0 || pthread_mutex_unlock(&rob_ok) != 0) {
    return fail(436);
  }

  if (pthread_create(&worker, NULL, robust_hold, &rob_bad) != 0) return fail(437);
  if (pthread_join(worker, &joined) != 0) return fail(437);
  rob_rc = pthread_mutex_lock(&rob_bad);
  if (rob_rc != EOWNERDEAD || pthread_mutex_unlock(&rob_bad) != EINVAL ||
      pthread_mutex_lock(&rob_bad) != ENOTRECOVERABLE) {
    return fail(437);
  }

  vpid = vfork();
  if (vpid < 0) return fail(438);
  if (vpid == 0) {
    vfork_marker = 1;
    _exit(42);
  }
  if (waitpid(vpid, &vst, 0) != vpid || !WIFEXITED(vst) ||
      WEXITSTATUS(vst) != 42 || vfork_marker != 0) {
    return fail(439);
  }
  return 0;
}

/* Fresh-boot test: temporarily change each global ceiling. */
static int check_limit(int which, unsigned long long initial,
                       unsigned long long cap) {
  unsigned long long above = cap + 1, seen = 0;
  if (daveos_syslimit(which, &cap, NULL) != 0) return -1;
  int ok = daveos_syslimit(which, &above, NULL) == -1 && errno == EINVAL &&
           daveos_syslimit(which, NULL, &seen) == 0 && seen == cap;
  if (daveos_syslimit(which, &initial, NULL) != 0) return -1;
  return ok && daveos_syslimit(which, NULL, &seen) == 0 && seen == initial
             ? 0 : -1;
}

/* Soft NOFILE stays 1024 and the boot hard limit stays 65536.
 * nr_open can be raised to DAVEOS_NR_OPEN_MAX, and RLIMIT_NOFILE
 * can follow it. */
static int check_245(void) {
  struct rlimit lim;
  unsigned long long nr = 0;
  if (getrlimit(RLIMIT_NOFILE, &lim) != 0 ||
      lim.rlim_cur != DAVEOS_NOFILE_SOFT_DEFAULT ||
      lim.rlim_max != DAVEOS_NR_OPEN_DEFAULT)
    return fail(470);
  if (daveos_syslimit(DAVEOS_LIMIT_NR_OPEN, NULL, &nr) != 0 ||
      nr != DAVEOS_NR_OPEN_DEFAULT)
    return fail(471);
  if (check_limit(DAVEOS_LIMIT_NR_OPEN, nr, DAVEOS_NR_OPEN_MAX) != 0)
    return fail(472);

  unsigned long long ceiling = DAVEOS_NR_OPEN_MAX;
  if (daveos_syslimit(DAVEOS_LIMIT_NR_OPEN, &ceiling, NULL) != 0)
    return fail(473);
  struct rlimit hi = lim;
  hi.rlim_max = DAVEOS_NR_OPEN_MAX;
  if (setrlimit(RLIMIT_NOFILE, &hi) != 0) return fail(474);
  hi.rlim_max = (rlim_t)DAVEOS_NR_OPEN_MAX + 1;
  if (setrlimit(RLIMIT_NOFILE, &hi) != -1 || errno != EINVAL) return fail(475);
  if (setrlimit(RLIMIT_NOFILE, &lim) != 0) return fail(476);
  if (daveos_syslimit(DAVEOS_LIMIT_NR_OPEN, &nr, NULL) != 0) return fail(477);
  printf("check_245 ok soft=%llu hard=%llu nr_open_max=%llu\n",
         (unsigned long long)lim.rlim_cur, (unsigned long long)lim.rlim_max,
         (unsigned long long)DAVEOS_NR_OPEN_MAX);
  return 0;
}

static int check_248(void) {
  unsigned long long pids, threads;
  struct rlimit limit;
  if (daveos_syslimit(DAVEOS_LIMIT_PID_MAX, NULL, &pids) != 0 ||
      daveos_syslimit(DAVEOS_LIMIT_THREADS_MAX, NULL, &threads) != 0 ||
      pids != DAVEOS_PID_MAX_DEFAULT || threads < DAVEOS_THREADS_MAX_DEFAULT ||
      getrlimit(RLIMIT_NPROC, &limit) != 0 || limit.rlim_cur != threads / 2 ||
      limit.rlim_max != threads / 2) return fail(440);
  if (check_limit(DAVEOS_LIMIT_PID_MAX, pids, DAVEOS_PID_CAP)) return fail(441);
  if (check_limit(DAVEOS_LIMIT_THREADS_MAX, threads, DAVEOS_THREADS_CAP))
    return fail(442);

  char a[256], b[256];
  if (dup2(1, 300) != 300) return fail(443);
  ssize_t n = readlink("/proc/self/fd/1", a, sizeof(a));
  ssize_t m = readlink("/proc/self/fd/300", b, sizeof(b));
  close(300);
  if (n <= 0 || n != m || memcmp(a, b, n) != 0) return fail(444);

  struct rlimit low = limit;
  low.rlim_max = threads + 1;
  if (setrlimit(RLIMIT_NPROC, &low) != -1 || errno != EINVAL) return fail(445);
  low = limit;
  low.rlim_cur = 0;
  if (setrlimit(RLIMIT_NPROC, &low) != 0) return fail(446);
  pid_t child = fork();
  if (child == 0) _exit(1);
  if (child != -1 || errno != EAGAIN) return fail(447);
  if (setrlimit(RLIMIT_NPROC, &limit) != 0) return fail(448);
  child = fork();
  if (child == 0) _exit(0);
  int status;
  if (child < 0 || waitpid(child, &status, 0) != child || status != 0)
    return fail(449);
  printf("check_248 ok pid_max=%llu threads-max=%llu nproc=%llu\n",
         pids, threads, (unsigned long long)limit.rlim_cur);
  return 0;
}

static int check_253(void) {
  if (sysconf(_SC_ARG_MAX) < 2 * 1024 * 1024) return fail(460);

  /* Ramfs/tmpfs files are limited by free RAM, not a 16 MiB constant. */
  const char* path = "/tmp/check253_big";
  unlink(path);
  int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) return fail(461);
  off_t big = 20 * 1024 * 1024;
  if (ftruncate(fd, big) != 0) {
    close(fd);
    unlink(path);
    return fail(462);
  }
  char buf[4096];
  memset(buf, 'R', sizeof(buf));
  if (pwrite(fd, buf, sizeof(buf), big - (off_t)sizeof(buf)) !=
      (ssize_t)sizeof(buf)) {
    close(fd);
    unlink(path);
    return fail(463);
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != big) {
    close(fd);
    unlink(path);
    return fail(464);
  }
  close(fd);
  unlink(path);

  /* Combined argv+env may exceed the old 128 KiB total (each string ≤128 KiB). */
  size_t each = 100 * 1024;
  char* e0 = (char*)malloc(each + 8);
  char* e1 = (char*)malloc(each + 8);
  if (e0 == NULL || e1 == NULL) {
    free(e0);
    free(e1);
    return fail(465);
  }
  memcpy(e0, "P0=", 3);
  memset(e0 + 3, 'E', each);
  e0[3 + each] = '\0';
  memcpy(e1, "P1=", 3);
  memset(e1 + 3, 'F', each);
  e1[3 + each] = '\0';
  char* child_argv[] = {(char*)"/bin/sh", (char*)"-c", (char*)"exit 0", NULL};
  char* child_env[] = {e0, e1, NULL};
  pid_t pid = fork();
  if (pid < 0) {
    free(e0);
    free(e1);
    return fail(466);
  }
  if (pid == 0) {
    execve(child_argv[0], child_argv, child_env);
    _exit(127);
  }
  free(e0);
  free(e1);
  int stcode = 0;
  if (waitpid(pid, &stcode, 0) != pid || !WIFEXITED(stcode) ||
      WEXITSTATUS(stcode) != 0) {
    return fail(467);
  }
  printf("check_253 ok arg_max=%ld ramfs=%lld\n", (long)sysconf(_SC_ARG_MAX),
         (long long)big);
  return 0;
}

static int check_252(void) {
  if (SOMAXCONN < 4096) return fail(450);

  /* Unix datagram: one message up to the Linux wmem_default size. */
  int u[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, u) != 0) return fail(451);
  size_t big = 212992;
  char* msg = (char*)malloc(big);
  char* got = (char*)malloc(big);
  if (msg == NULL || got == NULL) {
    free(msg);
    free(got);
    close(u[0]);
    close(u[1]);
    return fail(452);
  }
  memset(msg, 'U', big);
  if (send(u[0], msg, big, 0) != (ssize_t)big ||
      recv(u[1], got, big, 0) != (ssize_t)big || memcmp(msg, got, big) != 0) {
    free(msg);
    free(got);
    close(u[0]);
    close(u[1]);
    return fail(453);
  }
  free(msg);
  free(got);
  close(u[0]);
  close(u[1]);

  /* IPv4 UDP over loopback may be a full IP datagram (fragments). */
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in me;
  memset(&me, 0, sizeof(me));
  me.sin_family = AF_INET;
  me.sin_addr.s_addr = htonl(0x7f000001);
  if (s < 0 || bind(s, (struct sockaddr*)&me, sizeof(me)) != 0) {
    if (s >= 0) close(s);
    return fail(454);
  }
  socklen_t melen = sizeof(me);
  if (getsockname(s, (struct sockaddr*)&me, &melen) != 0) {
    close(s);
    return fail(455);
  }
  size_t udp = 20000;
  char* umsg = (char*)malloc(udp);
  char* ugot = (char*)malloc(udp);
  if (umsg == NULL || ugot == NULL) {
    free(umsg);
    free(ugot);
    close(s);
    return fail(456);
  }
  memset(umsg, 'V', udp);
  if (sendto(s, umsg, udp, 0, (struct sockaddr*)&me, sizeof(me)) !=
          (ssize_t)udp ||
      recvfrom(s, ugot, udp, 0, NULL, NULL) != (ssize_t)udp ||
      memcmp(umsg, ugot, udp) != 0) {
    free(umsg);
    free(ugot);
    close(s);
    return fail(457);
  }
  free(umsg);
  free(ugot);
  close(s);

  /* TCP receive buffer defaults to 64 KiB and can rise to 4 MiB. */
  int t = socket(AF_INET, SOCK_STREAM, 0);
  int rcv = 0;
  socklen_t rlen = sizeof(rcv);
  if (t < 0 || getsockopt(t, SOL_SOCKET, SO_RCVBUF, &rcv, &rlen) != 0 ||
      rcv != 65536) {
    if (t >= 0) close(t);
    return fail(458);
  }
  int want = 4 * 1024 * 1024;
  if (setsockopt(t, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want)) != 0 ||
      getsockopt(t, SOL_SOCKET, SO_RCVBUF, &rcv, &rlen) != 0 ||
      rcv != want) {
    close(t);
    return fail(459);
  }
  close(t);
  printf("check_252 ok somaxconn=%d unix=%zu udp=%zu tcp_rcv=%d\n", SOMAXCONN,
         big, udp, want);
  return 0;
}

static int cu_seq[8];
static int cu_n;

static void cu_mark(void* arg) {
  if (cu_n < 8) cu_seq[cu_n++] = (int)(intptr_t)arg;
}

static void cu_exit_rest(void* arg) {
  cu_mark(arg);
  pthread_exit((void*)9);
}

static void* cu_by_exit(void* arg) {
  (void)arg;
  pthread_cleanup_push(cu_mark, (void*)1);
  pthread_cleanup_push(cu_mark, (void*)2);
  pthread_exit((void*)0);
  pthread_cleanup_pop(0);
  pthread_cleanup_pop(0);
  return (void*)1;
}

static void* cu_by_return(void* arg) {
  (void)arg;
  pthread_cleanup_push(cu_mark, (void*)3);
  pthread_cleanup_pop(0);
  pthread_cleanup_push(cu_mark, (void*)4);
  pthread_cleanup_push(cu_mark, (void*)5);
  pthread_cleanup_pop(1);
  return (void*)0;
  pthread_cleanup_pop(0);
}

static volatile int cu_cancel_ready;

static void* cu_by_cancel(void* arg) {
  (void)arg;
  pthread_cleanup_push(cu_mark, (void*)6);
  cu_cancel_ready = 1;
  while (cu_cancel_ready == 1) sched_yield();
  pthread_testcancel();
  pthread_cleanup_pop(0);
  return (void*)1;
}

static void* cu_by_reexit(void* arg) {
  (void)arg;
  pthread_cleanup_push(cu_mark, (void*)7);
  pthread_cleanup_push(cu_exit_rest, (void*)8);
  pthread_exit((void*)0);
  pthread_cleanup_pop(0);
  pthread_cleanup_pop(0);
  return (void*)1;
}

static int check_234(void) {
  pthread_t th;
  void* value = (void*)1;
  cu_n = 0;
  if (pthread_create(&th, NULL, cu_by_exit, NULL) != 0) return fail(480);
  if (pthread_join(th, &value) != 0 || value != (void*)0) return fail(481);
  if (cu_n != 2 || cu_seq[0] != 2 || cu_seq[1] != 1) return fail(482);

  value = (void*)1;
  if (pthread_create(&th, NULL, cu_by_return, NULL) != 0) return fail(483);
  if (pthread_join(th, &value) != 0 || value != (void*)0) return fail(484);
  if (cu_n != 4 || cu_seq[2] != 5 || cu_seq[3] != 4) return fail(485);

  value = (void*)1;
  cu_cancel_ready = 0;
  if (pthread_create(&th, NULL, cu_by_cancel, NULL) != 0) return fail(486);
  while (cu_cancel_ready == 0) sched_yield();
  if (pthread_cancel(th) != 0) return fail(487);
  cu_cancel_ready = 2;
  if (pthread_join(th, &value) != 0 || value != PTHREAD_CANCELED) {
    return fail(487);
  }
  if (cu_n != 5 || cu_seq[4] != 6) return fail(488);

  value = (void*)1;
  if (pthread_create(&th, NULL, cu_by_reexit, NULL) != 0) return fail(489);
  if (pthread_join(th, &value) != 0 || value != (void*)9) return fail(490);
  if (cu_n != 7 || cu_seq[5] != 8 || cu_seq[6] != 7) return fail(491);
  return 0;
}

static int check_283(void) {
  char base1[] = "/usr/lib";
  char base2[] = "/usr/";
  char base3[] = "foo";
  char dir1[] = "/usr/lib";
  char dir2[] = "usr";
  char dir3[] = "/";
  char secret[8];
  char* shell;
  int found_sh = 0;
  int i;
  pid_t pid;
  int status = 0;
  gid_t old_egid;

  if (strcmp(basename(base1), "lib") != 0) return fail(500);
  if (strcmp(basename(base2), "usr") != 0) return fail(501);
  if (strcmp(basename(base3), "foo") != 0) return fail(502);
  if (strcmp(dirname(dir1), "/usr") != 0) return fail(503);
  if (strcmp(dirname(dir2), ".") != 0) return fail(504);
  if (strcmp(dirname(dir3), "/") != 0) return fail(505);

  memcpy(secret, "secret!", 8);
  explicit_bzero(secret, 7);
  for (i = 0; i < 7; i++) {
    if (secret[i] != 0) return fail(506);
  }

  setusershell();
  while ((shell = getusershell()) != NULL) {
    if (strcmp(shell, "/bin/sh") == 0) found_sh = 1;
  }
  endusershell();
  if (!found_sh) return fail(507);

  if (geteuid() == 0) {
    old_egid = getegid();
    if (setresgid((gid_t)-1, (gid_t)-1, (gid_t)-1) != 0) return fail(508);
    if (getegid() != old_egid) return fail(509);
    if (initgroups("dallison", 1000) != 0) return fail(510);
    if (setresgid(0, 0, 0) != 0) return fail(511);
    if (setgroups(0, NULL) != 0) return fail(512);
  }

  pid = fork();
  if (pid < 0) return fail(513);
  if (pid == 0) {
    if (daemon(1, 1) != 0) _exit(2);
    _exit(0);
  }
  if (waitpid(pid, &status, 0) != pid) return fail(514);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return fail(515);
  return 0;
}

int main(int argc, char** argv) {
  if (argc >= 2 && argv != NULL && argv[1] != NULL &&
      strcmp(argv[1], "checkmq") == 0) {
    if (check_mq() != 0) return 1;
    const char ok[] = "MQ_SIGSYS_OK\n";
    (void)write(1, ok, sizeof(ok) - 1);
    return 0;
  }
  if (argc >= 2 && argv != NULL && argv[1] != NULL &&
      strcmp(argv[1], "check253") == 0) {
    return check_253();
  }
  if (argc >= 2 && argv != NULL && argv[1] != NULL &&
      strcmp(argv[1], "check252") == 0) {
    return check_252();
  }
  if (argc >= 2 && argv != NULL && argv[1] != NULL &&
      strcmp(argv[1], "check248") == 0) {
    return check_248();
  }
  if (argc >= 2 && argv != NULL && argv[1] != NULL &&
      strcmp(argv[1], "check245") == 0) {
    return check_245();
  }
  if (argc >= 2 && argv != NULL && argv[1] != NULL &&
      strcmp(argv[1], "spawn184") == 0) {
    struct sched_param sp;
    int pol = sched_getscheduler(0);
    if (getpgid(0) != getpid()) return 2;
    if (pol != SCHED_OTHER) return 3;
    if (sched_getparam(0, &sp) != 0 || sp.sched_priority != 0) return 4;
    return 0;
  }
  if (argc >= 2 && argv != NULL && argv[1] != NULL &&
      strcmp(argv[1], "check183") == 0) {
    int rc = check_183();
    if (rc == 0) {
      const char ok[] = "check_183 ok\n";
      (void)write(1, ok, sizeof(ok) - 1);
    }
    return rc == 0 ? 0 : 1;
  }

  /* In the standalone smoke boot we own the system limits. */
  if (getpid() == 1 &&
      (check_248() != 0 || check_245() != 0 || check_252() != 0 ||
       check_253() != 0))
    return 1;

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
  pthread_attr_t actual;
  if (pthread_getattr_np(pt, &actual) != 0) {
    g_hold = 1;
    pthread_join(pt, NULL);
    return fail(520);
  }
  int valid = pthread_attr_getstack(&actual, &stack_addr, &stack_size) == 0 &&
              stack_addr != NULL && stack_size == 64u * 1024u &&
              pthread_attr_getguardsize(&actual, &guard_size) == 0 &&
              guard_size == 8192;
  pthread_attr_destroy(&actual);
  if (!valid) {
    g_hold = 1;
    pthread_join(pt, NULL);
    return fail(521);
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

  if (pthread_once(NULL, once_fn) != EINVAL ||
      pthread_once(&g_once, NULL) != EINVAL) {
    return fail(26);
  }
  pthread_t o1;
  pthread_t o2;
  if (pthread_create(&o1, NULL, once_call, NULL) != 0 ||
      !spin_flag(&g_once_entered, 1)) {
    return fail(27);
  }
  if (pthread_create(&o2, NULL, once_call, NULL) != 0) {
    g_once_release = 1;
    return fail(28);
  }
  g_once_release = 1;
  if (pthread_join(o1, NULL) != 0 || pthread_join(o2, NULL) != 0 ||
      g_once_n != 1 || pthread_once(&g_once, once_fn) != 0 || g_once_n != 1) {
    return fail(29);
  }

  if (pthread_rwlock_rdlock(&g_rw) != 0 ||
      pthread_rwlock_trywrlock(&g_rw) != EBUSY) {
    return fail(30);
  }
  pthread_t wr;
  if (pthread_create(&wr, NULL, wr_waiter, NULL) != 0 ||
      !spin_flag(&g_wr_entered, 1)) {
    return fail(31);
  }
  for (int i = 0; i < 100; i++) thrd_yield();
  if (g_wr_got != 0) {
    pthread_rwlock_unlock(&g_rw);
    return fail(32);
  }
  if (pthread_rwlock_unlock(&g_rw) != 0 || pthread_join(wr, NULL) != 0 ||
      g_wr_got != 1) {
    return fail(33);
  }
  if (pthread_rwlock_wrlock(&g_rw) != 0 ||
      pthread_rwlock_tryrdlock(&g_rw) != EDEADLK ||
      pthread_rwlock_unlock(&g_rw) != 0) {
    return fail(34);
  }

  if (pthread_mutex_lock(&g_pt_mtx) != 0) return fail(35);
  pthread_t tw;
  if (pthread_create(&tw, NULL, timed_locker, NULL) != 0 ||
      !spin_flag(&g_timed_done, 1) || g_timed_rc != ETIMEDOUT) {
    pthread_mutex_unlock(&g_pt_mtx);
    return fail(36);
  }
  pthread_mutex_unlock(&g_pt_mtx);
  if (pthread_join(tw, NULL) != 0) return fail(37);

  struct timespec past;
  if (clock_gettime(CLOCK_REALTIME, &past) != 0) return fail(38);
  if (pthread_mutex_lock(&g_cm) != 0) return fail(38);
  int timed = pthread_cond_timedwait(&g_cc, &g_cm, &past);
  pthread_mutex_unlock(&g_cm);
  if (timed != ETIMEDOUT) return fail(39);

  pthread_t cs;
  g_cond_go = 0;
  if (pthread_mutex_lock(&g_cm) != 0 ||
      pthread_create(&cs, NULL, cond_signaler, NULL) != 0) {
    return fail(40);
  }
  g_cond_go = 1;
  struct timespec soon;
  if (clock_gettime(CLOCK_REALTIME, &soon) != 0) return fail(41);
  add_ms(&soon, 1000);
  timed = pthread_cond_timedwait(&g_cc, &g_cm, &soon);
  pthread_mutex_unlock(&g_cm);
  if (pthread_join(cs, NULL) != 0 || timed != 0) return fail(42);

  struct sigaction sa;
  sa.sa_handler = on_usr1;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  if (sigaction(SIGUSR1, &sa, NULL) != 0) return fail(43);
  pthread_t sig_a;
  pthread_t sig_b;
  if (pthread_create(&sig_a, NULL, sig_worker, (void*)0) != 0 ||
      pthread_create(&sig_b, NULL, sig_worker, (void*)1) != 0 ||
      !spin_flag(&g_a_up, 1) || !spin_flag(&g_b_up, 1)) {
    return fail(44);
  }
  if (pthread_kill(sig_b, 0) != 0 ||
      pthread_kill((pthread_t)0x0ffffffeu, 0) != ESRCH ||
      pthread_kill(sig_b, 99) != EINVAL) {
    g_sig_stop = 1;
    return fail(45);
  }
  if (pthread_kill(sig_b, SIGUSR1) != 0) {
    g_sig_stop = 1;
    return fail(46);
  }
  for (int i = 0; i < 200; i++) thrd_yield();
  if (g_sig_hits != 0) {
    g_sig_stop = 1;
    return fail(47);
  }
  g_sig_release = 1;
  for (int i = 0; i < 1000000 && g_sig_hits == 0; i++) thrd_yield();
  if (g_sig_hits != 1 || g_sig_self != (unsigned long)sig_b) {
    g_sig_stop = 1;
    return fail(48);
  }
  g_b_masked = 0;
  g_sig_reblock = 1;
  if (!spin_flag(&g_b_masked, 1)) {
    g_sig_stop = 1;
    return fail(55);
  }
  g_sig_hits = 0;
  if (pthread_kill(sig_a, SIGUSR1) != 0) {
    g_sig_stop = 1;
    return fail(49);
  }
  for (int i = 0; i < 1000000 && g_sig_hits == 0; i++) thrd_yield();
  if (g_sig_hits != 1 || g_sig_self != (unsigned long)sig_a) {
    g_sig_stop = 1;
    return fail(50);
  }
  /* Process-directed SIGUSR1 reaches the thread that does not block it. */
  g_sig_hits = 0;
  sigset_t blocked;
  sigemptyset(&blocked);
  sigaddset(&blocked, SIGUSR1);
  if (pthread_sigmask(SIG_BLOCK, &blocked, NULL) != 0) {
    g_sig_stop = 1;
    return fail(51);
  }
  if (syscall(SYS_kill, (long)getpid(), SIGUSR1) != 0) {
    g_sig_stop = 1;
    return fail(52);
  }
  for (int i = 0; i < 1000000 && g_sig_hits == 0; i++) thrd_yield();
  if (g_sig_hits != 1 || g_sig_self != (unsigned long)sig_a) {
    g_sig_stop = 1;
    return fail(53);
  }
  pthread_sigmask(SIG_UNBLOCK, &blocked, NULL);
  g_sig_stop = 1;
  if (pthread_join(sig_a, NULL) != 0 || pthread_join(sig_b, NULL) != 0) {
    return fail(54);
  }

  /* RLIMIT_NPROC counts tasks for this uid, including the thread we add. */
  int tasks = nproc_now();
  struct rlimit old_nproc;
  if (tasks < 1 || getrlimit(RLIMIT_NPROC, &old_nproc) != 0 ||
      old_nproc.rlim_max < (rlim_t)tasks + 1) {
    return fail(56);
  }
  struct rlimit low_nproc = old_nproc;
  low_nproc.rlim_cur = (rlim_t)tasks;
  if (setrlimit(RLIMIT_NPROC, &low_nproc) != 0) return fail(57);
  pthread_t nth;
  g_nproc_hold = 0;
  int nrc = pthread_create(&nth, NULL, nproc_hold, NULL);
  if (nrc != EAGAIN) {
    g_nproc_hold = 1;
    if (nrc == 0) pthread_join(nth, NULL);
    setrlimit(RLIMIT_NPROC, &old_nproc);
    return fail(58);
  }
  pid_t kid = fork();
  if (kid == 0) _exit(0);
  if (kid > 0 || errno != EAGAIN) {
    if (kid > 0) {
      int st = 0;
      waitpid(kid, &st, 0);
    }
    setrlimit(RLIMIT_NPROC, &old_nproc);
    return fail(59);
  }
  low_nproc.rlim_cur = (rlim_t)tasks + 1;
  if (setrlimit(RLIMIT_NPROC, &low_nproc) != 0) {
    setrlimit(RLIMIT_NPROC, &old_nproc);
    return fail(60);
  }
  nrc = pthread_create(&nth, NULL, nproc_hold, NULL);
  if (nrc != 0) {
    setrlimit(RLIMIT_NPROC, &old_nproc);
    return fail(61);
  }
  pthread_t nth2;
  nrc = pthread_create(&nth2, NULL, nproc_hold, NULL);
  g_nproc_hold = 1;
  pthread_join(nth, NULL);
  if (nrc == 0) pthread_join(nth2, NULL);
  if (nrc != EAGAIN) {
    setrlimit(RLIMIT_NPROC, &old_nproc);
    return fail(62);
  }
  if (setrlimit(RLIMIT_NPROC, &old_nproc) != 0) return fail(63);

  struct sched_param sp;
  sp.sched_priority = 0;
  if (sched_getscheduler(0) != SCHED_OTHER) return fail(64);
  if (sched_setscheduler(0, SCHED_OTHER, &sp) != 0) return fail(65);
  sp.sched_priority = 1;
  if (sched_setscheduler(0, SCHED_OTHER, &sp) != -1 || errno != EINVAL) {
    return fail(66);
  }
  if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0 ||
      sched_getscheduler(0) != SCHED_FIFO) {
    return fail(67);
  }
  sp.sched_priority = 0;
  if (sched_setscheduler(0, SCHED_OTHER, &sp) != 0 ||
      sched_getscheduler(0) != SCHED_OTHER) {
    return fail(68);
  }

  /* A nice-0 spinner must leave CPU for a nice-19 child. */
  if (setpriority(PRIO_PROCESS, 0, 0) != 0) return fail(69);
  int fds[2];
  if (pipe(fds) != 0) return fail(70);
  pid_t nice_kid = fork();
  if (nice_kid == 0) {
    close(fds[0]);
    if (setpriority(PRIO_PROCESS, 0, 19) != 0) _exit(2);
    unsigned long n = spin_ms(100);
    if (write(fds[1], &n, sizeof(n)) != (ssize_t)sizeof(n)) _exit(3);
    _exit(0);
  }
  if (nice_kid < 0) return fail(71);
  close(fds[1]);
  unsigned long mine = spin_ms(400);
  int fl = fcntl(fds[0], F_GETFL, 0);
  fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);
  unsigned long theirs = 0;
  ssize_t got = read(fds[0], &theirs, sizeof(theirs));
  int st = 0;
  waitpid(nice_kid, &st, 0);
  close(fds[0]);
  if (got != (ssize_t)sizeof(theirs) || theirs == 0 || mine <= theirs) {
    return fail(72);
  }

  /* pread/pwrite do not move the file offset, including under O_APPEND. */
  int pfd = open("/tmp/pread_demo", O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (pfd < 0) return fail(73);
  if (write(pfd, "abcdefghij", 10) != 10 || lseek(pfd, 0, SEEK_SET) != 0) {
    return pread_fail(pfd, 74);
  }
  char pbuf[8];
  memset(pbuf, 0, sizeof(pbuf));
  if (pread(pfd, pbuf, 3, 4) != 3 || memcmp(pbuf, "efg", 3) != 0 ||
      lseek(pfd, 0, SEEK_CUR) != 0) {
    return pread_fail(pfd, 75);
  }
  if (pwrite(pfd, "XYZ", 3, 1) != 3 || lseek(pfd, 0, SEEK_CUR) != 0) {
    return pread_fail(pfd, 76);
  }
  if (pread(pfd, pbuf, 5, 0) != 5 || memcmp(pbuf, "aXYZe", 5) != 0) {
    return pread_fail(pfd, 77);
  }
  if (pread(pfd, pbuf, 1, (off_t)-1) != -1 || errno != EINVAL ||
      lseek(pfd, 0, SEEK_CUR) != 0) {
    return pread_fail(pfd, 78);
  }
  int pipes[2];
  if (pipe(pipes) != 0) return pread_fail(pfd, 79);
  if (write(pipes[1], "z", 1) != 1) {
    close(pipes[0]);
    close(pipes[1]);
    return pread_fail(pfd, 80);
  }
  if (pread(pipes[0], pbuf, 1, 0) != -1 || errno != ESPIPE ||
      pwrite(pipes[1], "q", 1, 0) != -1 || errno != ESPIPE) {
    close(pipes[0]);
    close(pipes[1]);
    return pread_fail(pfd, 81);
  }
  if (read(pipes[0], pbuf, 1) != 1 || pbuf[0] != 'z') {
    close(pipes[0]);
    close(pipes[1]);
    return pread_fail(pfd, 82);
  }
  close(pipes[0]);
  close(pipes[1]);
  int afd = open("/tmp/pread_demo", O_WRONLY | O_APPEND);
  if (afd < 0) return pread_fail(pfd, 83);
  if (pwrite(afd, "Q", 1, 0) != 1 || lseek(afd, 0, SEEK_CUR) != 0) {
    close(afd);
    return pread_fail(pfd, 84);
  }
  close(afd);
  if (lseek(pfd, 0, SEEK_CUR) != 0 || pread(pfd, pbuf, 1, 0) != 1 ||
      pbuf[0] != 'Q' || lseek(pfd, 0, SEEK_END) != 10) {
    return pread_fail(pfd, 85);
  }
  if (lseek(pfd, 4, SEEK_SET) != 4) return pread_fail(pfd, 86);
  struct PreadSlot slot_a = {pfd, 2, 'Y', 0};
  struct PreadSlot slot_b = {pfd, 7, 'h', 0};
  pthread_t ra;
  pthread_t rb;
  if (pthread_create(&ra, NULL, pread_racer, &slot_a) != 0) {
    return pread_fail(pfd, 87);
  }
  if (pthread_create(&rb, NULL, pread_racer, &slot_b) != 0) {
    pthread_join(ra, NULL);
    return pread_fail(pfd, 88);
  }
  struct timespec race_start;
  if (clock_gettime(CLOCK_MONOTONIC, &race_start) != 0) {
    pthread_join(ra, NULL);
    pthread_join(rb, NULL);
    return pread_fail(pfd, 89);
  }
  for (;;) {
    if (lseek(pfd, 9, SEEK_SET) != 9 || lseek(pfd, 1, SEEK_SET) != 1) {
      pthread_join(ra, NULL);
      pthread_join(rb, NULL);
      return pread_fail(pfd, 90);
    }
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) break;
    long long dus =
        ((long long)now.tv_sec - (long long)race_start.tv_sec) * 1000000LL +
        ((long long)now.tv_nsec - (long long)race_start.tv_nsec) / 1000LL;
    if (dus >= 200000LL) break;
  }
  if (lseek(pfd, 4, SEEK_SET) != 4) {
    pthread_join(ra, NULL);
    pthread_join(rb, NULL);
    return pread_fail(pfd, 91);
  }
  if (pthread_join(ra, NULL) != 0 || pthread_join(rb, NULL) != 0 ||
      slot_a.bad || slot_b.bad || lseek(pfd, 0, SEEK_CUR) != 4) {
    return pread_fail(pfd, 92);
  }
  close(pfd);
  unlink("/tmp/pread_demo");

  /* flock follows the open file; record locks follow the process. */
  int lfd = open("/tmp/lock_demo", O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (lfd < 0) return fail(93);
  if (flock(lfd, LOCK_EX) != 0) return lock_fail(lfd, 94);
  int ldup = dup(lfd);
  if (ldup < 0 || flock(ldup, LOCK_EX) != 0) return lock_fail(lfd, 95);
  int lpipe[2];
  if (pipe(lpipe) != 0) return lock_fail(lfd, 96);
  pid_t lkid = fork();
  if (lkid == 0) {
    close(lpipe[0]);
    int other = open("/tmp/lock_demo", O_RDWR);
    char st = 1;
    if (other >= 0 && flock(other, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN) {
      st = 0;
    }
    if (write(lpipe[1], &st, 1) != 1) _exit(2);
    _exit(0);
  }
  if (lkid < 0) return lock_fail(lfd, 97);
  close(lpipe[1]);
  char lst = 1;
  if (read(lpipe[0], &lst, 1) != 1 || lst != 0) {
    close(lpipe[0]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 98);
  }
  waitpid(lkid, NULL, 0);
  close(lpipe[0]);
  if (flock(lfd, LOCK_UN) != 0) return lock_fail(lfd, 99);
  if (flock(lfd, LOCK_SH) != 0) return lock_fail(lfd, 102);
  if (pipe(lpipe) != 0) return lock_fail(lfd, 100);
  lkid = fork();
  if (lkid == 0) {
    close(lpipe[0]);
    int other = open("/tmp/lock_demo", O_RDWR);
    char st = 1;
    if (other >= 0 && flock(other, LOCK_SH) == 0 &&
        flock(other, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN) {
      st = 0;
    }
    if (write(lpipe[1], &st, 1) != 1) _exit(2);
    _exit(0);
  }
  if (lkid < 0) return lock_fail(lfd, 101);
  close(lpipe[1]);
  lst = 1;
  if (read(lpipe[0], &lst, 1) != 1 || lst != 0) {
    close(lpipe[0]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 103);
  }
  waitpid(lkid, NULL, 0);
  close(lpipe[0]);
  if (flock(lfd, LOCK_UN) != 0) return lock_fail(lfd, 104);
  close(ldup);

  if (setlk(lfd, F_WRLCK, 0, 4, F_SETLK) != 0) return lock_fail(lfd, 105);
  if (pipe(lpipe) != 0) return lock_fail(lfd, 106);
  pid_t parent = getpid();
  lkid = fork();
  if (lkid == 0) {
    close(lpipe[0]);
    char st = 1;
    if (setlk(lfd, F_WRLCK, 0, 1, F_SETLK) == -1 && errno == EAGAIN &&
        setlk(lfd, F_RDLCK, 4, 4, F_SETLK) == 0) {
      struct flock fl;
      memset(&fl, 0, sizeof(fl));
      fl.l_type = F_WRLCK;
      fl.l_whence = SEEK_SET;
      fl.l_start = 2;
      fl.l_len = 1;
      if (fcntl(lfd, F_GETLK, &fl) == 0 && fl.l_type == F_WRLCK &&
          fl.l_pid == parent && fl.l_start == 0 && fl.l_len == 4) {
        st = 0;
      }
    }
    if (write(lpipe[1], &st, 1) != 1) _exit(2);
    _exit(0);
  }
  if (lkid < 0) return lock_fail(lfd, 107);
  close(lpipe[1]);
  lst = 1;
  if (read(lpipe[0], &lst, 1) != 1 || lst != 0) {
    close(lpipe[0]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 108);
  }
  waitpid(lkid, NULL, 0);
  close(lpipe[0]);
  if (setlk(lfd, F_UNLCK, 0, 4, F_SETLK) != 0) return lock_fail(lfd, 109);
  int rd = open("/tmp/lock_demo", O_RDONLY);
  if (rd < 0 || setlk(rd, F_WRLCK, 0, 1, F_SETLK) != -1 || errno != EBADF) {
    if (rd >= 0) close(rd);
    return lock_fail(lfd, 110);
  }
  close(rd);
  struct flock bad;
  memset(&bad, 0, sizeof(bad));
  bad.l_type = F_WRLCK;
  bad.l_whence = SEEK_SET;
  bad.l_start = -1;
  bad.l_len = 1;
  if (fcntl(lfd, F_SETLK, &bad) != -1 || errno != EINVAL) {
    return lock_fail(lfd, 111);
  }

  /* Closing any descriptor drops the process's record locks. */
  if (setlk(lfd, F_WRLCK, 0, 1, F_SETLK) != 0) return lock_fail(lfd, 112);
  int ldup2 = dup(lfd);
  if (ldup2 < 0) return lock_fail(lfd, 113);
  close(lfd);
  lfd = -1;
  if (pipe(lpipe) != 0) {
    close(ldup2);
    return lock_fail(-1, 114);
  }
  lkid = fork();
  if (lkid == 0) {
    close(lpipe[0]);
    char st = setlk(ldup2, F_WRLCK, 0, 1, F_SETLK) == 0 ? 0 : 1;
    if (write(lpipe[1], &st, 1) != 1) _exit(2);
    _exit(0);
  }
  if (lkid < 0) {
    close(lpipe[0]);
    close(lpipe[1]);
    close(ldup2);
    return lock_fail(-1, 115);
  }
  close(lpipe[1]);
  lst = 1;
  if (read(lpipe[0], &lst, 1) != 1 || lst != 0) {
    close(lpipe[0]);
    waitpid(lkid, NULL, 0);
    close(ldup2);
    return lock_fail(-1, 116);
  }
  waitpid(lkid, NULL, 0);
  close(lpipe[0]);
  lfd = ldup2;

  /* F_SETLKW sleeps until the holder unlocks. */
  if (setlk(lfd, F_WRLCK, 0, 1, F_SETLK) != 0) return lock_fail(lfd, 117);
  if (pipe(lpipe) != 0) return lock_fail(lfd, 118);
  lkid = fork();
  if (lkid == 0) {
    close(lpipe[0]);
    char st = setlk(lfd, F_WRLCK, 0, 1, F_SETLKW) == 0 ? 0 : 1;
    if (write(lpipe[1], &st, 1) != 1) _exit(2);
    _exit(0);
  }
  if (lkid < 0) return lock_fail(lfd, 119);
  close(lpipe[1]);
  sched_yield();
  spin_ms(200);
  if (setlk(lfd, F_UNLCK, 0, 1, F_SETLK) != 0) {
    close(lpipe[0]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 120);
  }
  spin_ms(200);
  int lfl = fcntl(lpipe[0], F_GETFL, 0);
  fcntl(lpipe[0], F_SETFL, lfl | O_NONBLOCK);
  lst = 1;
  if (read(lpipe[0], &lst, 1) != 1 || lst != 0) {
    close(lpipe[0]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 121);
  }
  waitpid(lkid, NULL, 0);
  close(lpipe[0]);

  /* Two processes each holding a byte, then waiting on the other, is EDEADLK. */
  if (setlk(lfd, F_WRLCK, 0, 1, F_SETLK) != 0) return lock_fail(lfd, 122);
  if (pipe(lpipe) != 0) return lock_fail(lfd, 123);
  int lgo[2];
  if (pipe(lgo) != 0) return lock_fail(lfd, 124);
  lkid = fork();
  if (lkid == 0) {
    close(lpipe[0]);
    close(lgo[1]);
    if (setlk(lfd, F_WRLCK, 1, 1, F_SETLK) != 0) _exit(2);
    char ready = 1;
    if (write(lpipe[1], &ready, 1) != 1) _exit(2);
    if (read(lgo[0], &ready, 1) != 1) _exit(2);
    int rc = setlk(lfd, F_WRLCK, 0, 1, F_SETLKW);
    char st = rc == 0 ? 0 : (char)errno;
    if (write(lpipe[1], &st, 1) != 1) _exit(2);
    _exit(0);
  }
  if (lkid < 0) return lock_fail(lfd, 125);
  close(lpipe[1]);
  close(lgo[0]);
  lst = 0;
  if (read(lpipe[0], &lst, 1) != 1 || lst != 1) {
    close(lpipe[0]);
    close(lgo[1]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 126);
  }
  g_lock_fd = lfd;
  pthread_t locker;
  if (pthread_create(&locker, NULL, lock_waiter, NULL) != 0) {
    close(lpipe[0]);
    close(lgo[1]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 127);
  }
  sched_yield();
  spin_ms(200);
  if (write(lgo[1], &lst, 1) != 1) {
    setlk(lfd, F_UNLCK, 0, 1, F_SETLK);
    pthread_join(locker, NULL);
    close(lpipe[0]);
    close(lgo[1]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 128);
  }
  spin_ms(200);
  lfl = fcntl(lpipe[0], F_GETFL, 0);
  fcntl(lpipe[0], F_SETFL, lfl | O_NONBLOCK);
  lst = 0;
  ssize_t ln = read(lpipe[0], &lst, 1);
  if (ln != 1) {
    setlk(lfd, F_UNLCK, 0, 1, F_SETLK);
    spin_ms(200);
    read(lpipe[0], &lst, 1);
    pthread_join(locker, NULL);
    close(lpipe[0]);
    close(lgo[1]);
    waitpid(lkid, NULL, 0);
    return lock_fail(lfd, 129);
  }
  pthread_join(locker, NULL);
  close(lpipe[0]);
  close(lgo[1]);
  waitpid(lkid, NULL, 0);
  setlk(lfd, F_UNLCK, 0, 1, F_SETLK);
  setlk(lfd, F_UNLCK, 1, 1, F_SETLK);
  if (lst != (char)EDEADLK) return lock_fail(lfd, 130);

  /* OFD locks follow the open file: survive dup; drop on last close. */
  if (setlk(lfd, F_WRLCK, 0, 2, F_OFD_SETLK) != 0) return lock_fail(lfd, 452);
  int ofd_dup = dup(lfd);
  if (ofd_dup < 0) return lock_fail(lfd, 452);
  if (setlk(ofd_dup, F_WRLCK, 0, 2, F_OFD_SETLK) != 0) {
    close(ofd_dup);
    return lock_fail(lfd, 453);
  }
  int ofd_other = open("/tmp/lock_demo", O_RDWR);
  if (ofd_other < 0) {
    close(ofd_dup);
    return lock_fail(lfd, 454);
  }
  if (setlk(ofd_other, F_WRLCK, 0, 1, F_OFD_SETLK) != -1 || errno != EAGAIN) {
    close(ofd_other);
    close(ofd_dup);
    return lock_fail(lfd, 455);
  }
  {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 1;
    if (fcntl(ofd_other, F_OFD_GETLK, &fl) != 0 || fl.l_type != F_WRLCK ||
        fl.l_pid != 0) {
      close(ofd_other);
      close(ofd_dup);
      return lock_fail(lfd, 455);
    }
  }
  close(ofd_other);
  /* Same OFD: SETLK on the dup is a no-op success. */
  if (setlk(lfd, F_WRLCK, 0, 2, F_OFD_SETLK) != 0) {
    close(ofd_dup);
    return lock_fail(lfd, 456);
  }
  close(ofd_dup);
  /* Closing one of two descriptors must keep the OFD lock. */
  ofd_other = open("/tmp/lock_demo", O_RDWR);
  if (ofd_other < 0 ||
      setlk(ofd_other, F_WRLCK, 0, 1, F_OFD_SETLK) != -1 || errno != EAGAIN) {
    if (ofd_other >= 0) close(ofd_other);
    return lock_fail(lfd, 457);
  }
  close(ofd_other);
  close(lfd);
  /* Last close drops the OFD lock; a fresh open can take it. */
  lfd = open("/tmp/lock_demo", O_RDWR);
  if (lfd < 0 || setlk(lfd, F_WRLCK, 0, 1, F_OFD_SETLK) != 0) {
    return lock_fail(lfd, 459);
  }
  close(lfd);
  unlink("/tmp/lock_demo");

  /* F_GETPIPE_SZ / F_SETPIPE_SZ talk to the pipe, and the size rounds up. */
  int psz[2];
  if (pipe(psz) != 0) return fail(131);
  if (fcntl(psz[0], F_GETPIPE_SZ) != 65536) {
    close(psz[0]);
    close(psz[1]);
    return fail(132);
  }
  if (fcntl(psz[1], F_SETPIPE_SZ, 1) != 4096 ||
      fcntl(psz[0], F_GETPIPE_SZ) != 4096) {
    close(psz[0]);
    close(psz[1]);
    return fail(133);
  }
  if (fcntl(psz[0], F_SETPIPE_SZ, 4097) != 8192) {
    close(psz[0]);
    close(psz[1]);
    return fail(134);
  }
  if (write(psz[1], "hello", 5) != 5 ||
      fcntl(psz[1], F_SETPIPE_SZ, 65536) != 65536) {
    close(psz[0]);
    close(psz[1]);
    return fail(135);
  }
  char back[5];
  if (read(psz[0], back, 5) != 5 || memcmp(back, "hello", 5) != 0) {
    close(psz[0]);
    close(psz[1]);
    return fail(136);
  }
  if (fcntl(psz[0], F_SETPIPE_SZ, 8192) != 8192) {
    close(psz[0]);
    close(psz[1]);
    return fail(137);
  }
  char blob[5000];
  memset(blob, 'p', sizeof(blob));
  if (write(psz[1], blob, sizeof(blob)) != (ssize_t)sizeof(blob)) {
    close(psz[0]);
    close(psz[1]);
    return fail(138);
  }
  if (fcntl(psz[0], F_SETPIPE_SZ, 4096) != -1 || errno != EBUSY ||
      fcntl(psz[1], F_GETPIPE_SZ) != 8192) {
    close(psz[0]);
    close(psz[1]);
    return fail(139);
  }
  if (fcntl(1, F_GETPIPE_SZ) != -1 || errno != EINVAL ||
      fcntl(psz[0], F_SETPIPE_SZ, 0) != -1 || errno != EINVAL ||
      fcntl(psz[0], F_SETPIPE_SZ, 2 * 1024 * 1024) != -1 || errno != EPERM) {
    close(psz[0]);
    close(psz[1]);
    return fail(140);
  }
  if (read(psz[0], blob, sizeof(blob)) != (ssize_t)sizeof(blob) ||
      fcntl(psz[0], F_SETPIPE_SZ, 4096) != 4096) {
    close(psz[0]);
    close(psz[1]);
    return fail(141);
  }
  char full[4096];
  memset(full, 'f', sizeof(full));
  if (write(psz[1], full, sizeof(full)) != (ssize_t)sizeof(full)) {
    close(psz[0]);
    close(psz[1]);
    return fail(142);
  }
  pid_t psz_kid = fork();
  if (psz_kid == 0) {
    char b = 'z';
    if (write(psz[1], &b, 1) != 1) _exit(1);
    _exit(0);
  }
  if (psz_kid < 0) {
    close(psz[0]);
    close(psz[1]);
    return fail(143);
  }
  sched_yield();
  spin_ms(200);
  if (fcntl(psz[0], F_SETPIPE_SZ, 8192) != 8192) {
    kill(psz_kid, SIGKILL);
    waitpid(psz_kid, NULL, 0);
    close(psz[0]);
    close(psz[1]);
    return fail(144);
  }
  spin_ms(200);
  int psz_st = 0;
  if (waitpid(psz_kid, &psz_st, WNOHANG) != psz_kid) {
    kill(psz_kid, SIGKILL);
    waitpid(psz_kid, NULL, 0);
    close(psz[0]);
    close(psz[1]);
    return fail(145);
  }
  char gotb[4097];
  if (read(psz[0], gotb, sizeof(gotb)) != (ssize_t)sizeof(gotb) ||
      gotb[4096] != 'z') {
    close(psz[0]);
    close(psz[1]);
    return fail(146);
  }
  close(psz[0]);
  close(psz[1]);

  /* umask applies to a new file and a new directory, and a child inherits it.
   * Opening an existing file does not change its mode. */
  mode_t uprev = umask(0077);
  if (uprev != 0022) {
    return fail(147);
  }
  int ufd = open("/tmp/umask_demo", O_CREAT | O_RDWR | O_EXCL, 0666);
  struct stat ust;
  if (ufd < 0 || fstat(ufd, &ust) != 0 || (ust.st_mode & 0777) != 0600) {
    if (ufd >= 0) close(ufd);
    umask(0022);
    return fail(148);
  }
  close(ufd);
  if (umask(0) != 0077) {
    umask(0022);
    return fail(149);
  }
  ufd = open("/tmp/umask_demo", O_CREAT | O_RDWR, 0666);
  if (ufd < 0 || fstat(ufd, &ust) != 0 || (ust.st_mode & 0777) != 0600) {
    if (ufd >= 0) close(ufd);
    umask(0022);
    return fail(150);
  }
  close(ufd);
  unlink("/tmp/umask_demo");
  if (mkdir("/tmp/umask_dir", 0777) != 0 || stat("/tmp/umask_dir", &ust) != 0 ||
      (ust.st_mode & 0777) != 0777) {
    umask(0022);
    return fail(151);
  }
  rmdir("/tmp/umask_dir");
  if (umask(0027) != 0) {
    umask(0022);
    return fail(152);
  }
  ufd = open("/tmp/umask_demo2", O_CREAT | O_RDWR | O_EXCL, 0666);
  if (ufd < 0 || fstat(ufd, &ust) != 0 || (ust.st_mode & 0777) != 0640) {
    if (ufd >= 0) close(ufd);
    unlink("/tmp/umask_demo2");
    umask(0022);
    return fail(153);
  }
  close(ufd);
  unlink("/tmp/umask_demo2");
  if (mkdir("/tmp/umask_dir", 0777) != 0 || stat("/tmp/umask_dir", &ust) != 0 ||
      (ust.st_mode & 0777) != 0750) {
    rmdir("/tmp/umask_dir");
    umask(0022);
    return fail(154);
  }
  rmdir("/tmp/umask_dir");
  pid_t umask_kid = fork();
  if (umask_kid == 0) {
    if (umask(0) != 0027) _exit(1);
    _exit(0);
  }
  if (umask_kid < 0) {
    umask(0022);
    return fail(155);
  }
  int umask_st = 0;
  if (waitpid(umask_kid, &umask_st, 0) != umask_kid || umask_st != 0) {
    umask(0022);
    return fail(156);
  }
  if (umask(0022) != 0027) {
    return fail(157);
  }

  /* A FIFO is a named pipe. mkfifo applies umask, a write-only nonblock open
   * with no reader is ENXIO, and either end blocks until the other opens. */
  if (mkfifo("/tmp/fifo_demo", 0666) != 0) {
    return fail(158);
  }
  if (stat("/tmp/fifo_demo", &ust) != 0 || !S_ISFIFO(ust.st_mode) ||
      (ust.st_mode & 0777) != 0644) {
    unlink("/tmp/fifo_demo");
    return fail(159);
  }
  if (mkfifo("/tmp/fifo_demo", 0666) == 0 || errno != EEXIST) {
    unlink("/tmp/fifo_demo");
    return fail(160);
  }
  errno = 0;
  if (open("/tmp/fifo_demo", O_WRONLY | O_NONBLOCK) != -1 || errno != ENXIO) {
    unlink("/tmp/fifo_demo");
    return fail(161);
  }
  pid_t fifo_kid = fork();
  if (fifo_kid == 0) {
    int rfd = open("/tmp/fifo_demo", O_RDONLY);
    if (rfd < 0) _exit(1);
    char msg[2];
    if (read(rfd, msg, 2) != 2 || msg[0] != 'h' || msg[1] != 'i') _exit(2);
    char extra = 0;
    if (read(rfd, &extra, 1) != 0) _exit(3);
    _exit(0);
  }
  if (fifo_kid < 0) {
    unlink("/tmp/fifo_demo");
    return fail(162);
  }
  int wfd = open("/tmp/fifo_demo", O_WRONLY);
  if (wfd < 0) {
    kill(fifo_kid, SIGKILL);
    waitpid(fifo_kid, NULL, 0);
    unlink("/tmp/fifo_demo");
    return fail(163);
  }
  if (write(wfd, "hi", 2) != 2) {
    close(wfd);
    kill(fifo_kid, SIGKILL);
    waitpid(fifo_kid, NULL, 0);
    unlink("/tmp/fifo_demo");
    return fail(164);
  }
  close(wfd);
  int fifo_st = 0;
  if (waitpid(fifo_kid, &fifo_st, 0) != fifo_kid || fifo_st != 0) {
    unlink("/tmp/fifo_demo");
    return fail(165);
  }
  unlink("/tmp/fifo_demo");
  if (mkfifo("/tmp/fifo_demo", 0666) != 0) {
    return fail(166);
  }
  int rfd = open("/tmp/fifo_demo", O_RDONLY | O_NONBLOCK);
  char one = 0;
  if (rfd < 0 || read(rfd, &one, 1) != 0) {
    if (rfd >= 0) close(rfd);
    unlink("/tmp/fifo_demo");
    return fail(167);
  }
  close(rfd);
  unlink("/tmp/fifo_demo");
  if (umask(0077) != 0022) {
    umask(0022);
    return fail(168);
  }
  if (mkfifo("/tmp/fifo_demo", 0666) != 0 || stat("/tmp/fifo_demo", &ust) != 0 ||
      (ust.st_mode & 0777) != 0600) {
    unlink("/tmp/fifo_demo");
    umask(0022);
    return fail(169);
  }
  unlink("/tmp/fifo_demo");
  if (umask(0022) != 0077) {
    return fail(170);
  }

  /* mknod is the shell path to the same nodes: a FIFO, and a character
   * device whose number is major 0, minor 4 (the null device). */
  if (mknod("/tmp/mknod_fifo", S_IFIFO | 0666, 0) != 0 ||
      stat("/tmp/mknod_fifo", &ust) != 0 || !S_ISFIFO(ust.st_mode) ||
      (ust.st_mode & 0777) != 0644) {
    unlink("/tmp/mknod_fifo");
    return fail(171);
  }
  unlink("/tmp/mknod_fifo");
  if (mknod("/tmp/mknod_null", S_IFCHR | 0666, makedev(0, 4)) != 0 ||
      stat("/tmp/mknod_null", &ust) != 0 || !S_ISCHR(ust.st_mode)) {
    unlink("/tmp/mknod_null");
    return fail(172);
  }
  int nfd = open("/tmp/mknod_null", O_RDWR);
  char nb = 'q';
  if (nfd < 0 || write(nfd, &nb, 1) != 1 || read(nfd, &nb, 1) != 0) {
    if (nfd >= 0) close(nfd);
    unlink("/tmp/mknod_null");
    return fail(173);
  }
  close(nfd);
  unlink("/tmp/mknod_null");
  if (mknod("/tmp/mknod_blk", S_IFBLK | 0666, makedev(0, 2)) != 0 ||
      stat("/tmp/mknod_blk", &ust) != 0 || !S_ISBLK(ust.st_mode)) {
    unlink("/tmp/mknod_blk");
    return fail(174);
  }
  unlink("/tmp/mknod_blk");

  /* Unnamed semaphores sleep on the count word. A pshared one in a shared
   * mapping wakes the other process. Named sem_open is that mapping. */
  sem_t local_sem;
  if (sem_init(&local_sem, 2, 0) != -1 || errno != EINVAL ||
      sem_init(&local_sem, 0, 100000) != -1 || errno != EINVAL) {
    return fail(175);
  }
  if (sem_init(&local_sem, 0, 0) != 0 || sem_trywait(&local_sem) != -1 ||
      errno != EAGAIN) {
    return fail(176);
  }
  struct timespec sem_past;
  if (clock_gettime(CLOCK_REALTIME, &sem_past) != 0) return fail(177);
  sem_past.tv_sec -= 1;
  if (sem_timedwait(&local_sem, &sem_past) != -1 || errno != ETIMEDOUT) {
    return fail(177);
  }
  if (sem_post(&local_sem) != 0) return fail(176);
  int sem_val = -1;
  if (sem_getvalue(&local_sem, &sem_val) != 0 || sem_val != 1 ||
      sem_trywait(&local_sem) != 0 || sem_getvalue(&local_sem, &sem_val) != 0 ||
      sem_val != 0) {
    return fail(176);
  }
  struct SemWaitArg sw;
  sw.sem = &local_sem;
  sw.ready = 0;
  sw.rc = -1;
  pthread_t sem_th;
  if (pthread_create(&sem_th, NULL, sem_wait_thread, &sw) != 0) {
    sem_destroy(&local_sem);
    return fail(178);
  }
  while (sw.ready == 0) thrd_yield();
  if (sem_post(&local_sem) != 0 || pthread_join(sem_th, NULL) != 0 ||
      sw.rc != 0) {
    sem_destroy(&local_sem);
    return fail(178);
  }
  sem_destroy(&local_sem);

  shm_unlink("/psem171");
  int sfd = shm_open("/psem171", O_RDWR | O_CREAT | O_EXCL, 0666);
  if (sfd < 0 || ftruncate(sfd, 4096) != 0) {
    if (sfd >= 0) close(sfd);
    shm_unlink("/psem171");
    return fail(179);
  }
  struct Psem {
    sem_t sem;
    volatile int flag;
  };
  struct Psem* ps = (struct Psem*)mmap(
      NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
  close(sfd);
  if (ps == MAP_FAILED || sem_init(&ps->sem, 1, 0) != 0) {
    if (ps != MAP_FAILED) munmap(ps, 4096);
    shm_unlink("/psem171");
    return fail(179);
  }
  ps->flag = 0;
  pid_t sem_kid = fork();
  if (sem_kid == 0) {
    while (ps->flag == 0) thrd_yield();
    _exit(sem_post(&ps->sem) == 0 ? 0 : 1);
  }
  if (sem_kid < 0) {
    munmap(ps, 4096);
    shm_unlink("/psem171");
    return fail(179);
  }
  ps->flag = 1;
  struct timespec sem_dl;
  if (clock_gettime(CLOCK_REALTIME, &sem_dl) != 0) {
    kill(sem_kid, SIGKILL);
    waitpid(sem_kid, NULL, 0);
    munmap(ps, 4096);
    shm_unlink("/psem171");
    return fail(179);
  }
  add_ms(&sem_dl, 1000);
  if (sem_timedwait(&ps->sem, &sem_dl) != 0) {
    kill(sem_kid, SIGKILL);
    waitpid(sem_kid, NULL, 0);
    munmap(ps, 4096);
    shm_unlink("/psem171");
    return fail(179);
  }
  int sem_st = 0;
  if (waitpid(sem_kid, &sem_st, 0) != sem_kid || sem_st != 0) {
    munmap(ps, 4096);
    shm_unlink("/psem171");
    return fail(179);
  }
  sem_destroy(&ps->sem);
  munmap(ps, 4096);
  shm_unlink("/psem171");

  sem_unlink("/nsem171");
  sem_t* named = sem_open("/nsem171", O_CREAT | O_EXCL, 0644, 0);
  if (named == SEM_FAILED || sem_getvalue(named, &sem_val) != 0 ||
      sem_val != 0) {
    if (named != SEM_FAILED) sem_close(named);
    sem_unlink("/nsem171");
    return fail(180);
  }
  sem_kid = fork();
  if (sem_kid == 0) {
    _exit(sem_post(named) == 0 ? 0 : 1);
  }
  if (sem_kid < 0 || clock_gettime(CLOCK_REALTIME, &sem_dl) != 0) {
    if (sem_kid > 0) {
      kill(sem_kid, SIGKILL);
      waitpid(sem_kid, NULL, 0);
    }
    sem_close(named);
    sem_unlink("/nsem171");
    return fail(180);
  }
  add_ms(&sem_dl, 1000);
  if (sem_timedwait(named, &sem_dl) != 0) {
    kill(sem_kid, SIGKILL);
    waitpid(sem_kid, NULL, 0);
    sem_close(named);
    sem_unlink("/nsem171");
    return fail(180);
  }
  sem_st = 0;
  if (waitpid(sem_kid, &sem_st, 0) != sem_kid || sem_st != 0 ||
      sem_close(named) != 0 || sem_unlink("/nsem171") != 0 ||
      sem_open("/nsem171", 0) != SEM_FAILED) {
    return fail(180);
  }

  mqd_t mq = mq_open("/mq171", O_RDWR | O_CREAT | O_EXCL, 0644, NULL);
  struct mq_attr mat;
  if (mq < 0 || mq_getattr(mq, &mat) != 0 || mat.mq_maxmsg != 8 ||
      mat.mq_msgsize != 256) {
    if (mq >= 0) mq_close(mq);
    mq_unlink("/mq171");
    return fail(181);
  }
  struct sigaction mq_sa;
  mq_sa.sa_handler = on_mq_note;
  sigemptyset(&mq_sa.sa_mask);
  mq_sa.sa_flags = 0;
  struct sigevent sev;
  memset(&sev, 0, sizeof(sev));
  sev.sigev_notify = SIGEV_SIGNAL;
  sev.sigev_signo = SIGUSR2;
  g_mq_note = 0;
  if (sigaction(SIGUSR2, &mq_sa, NULL) != 0 || mq_notify(mq, &sev) != 0 ||
      mq_send(mq, "low", 3, 1) != 0 || g_mq_note != 1 ||
      mq_send(mq, "high", 4, 5) != 0) {
    mq_close(mq);
    mq_unlink("/mq171");
    return fail(183);
  }
  char mbuf[256];
  unsigned mprio = 0;
  ssize_t mn = mq_receive(mq, mbuf, sizeof(mbuf), &mprio);
  if (mn != 4 || mprio != 5 || memcmp(mbuf, "high", 4) != 0) {
    mq_close(mq);
    mq_unlink("/mq171");
    return fail(181);
  }
  mn = mq_receive(mq, mbuf, sizeof(mbuf), &mprio);
  if (mn != 3 || mprio != 1 || memcmp(mbuf, "low", 3) != 0) {
    mq_close(mq);
    mq_unlink("/mq171");
    return fail(181);
  }
  struct mq_attr nonblock_attr;
  memset(&nonblock_attr, 0, sizeof(nonblock_attr));
  nonblock_attr.mq_flags = O_NONBLOCK;
  if (mq_setattr(mq, &nonblock_attr, NULL) != 0) {
    mq_close(mq);
    mq_unlink("/mq171");
    return fail(182);
  }
  for (int i = 0; i < 8; i++) {
    if (mq_send(mq, "x", 1, 0) != 0) {
      mq_close(mq);
      mq_unlink("/mq171");
      return fail(182);
    }
  }
  if (mq_send(mq, "x", 1, 0) != -1 || errno != EAGAIN ||
      mq_unlink("/mq171") != 0 || mq_close(mq) != 0 ||
      mq_open("/mq171", O_RDWR) != (mqd_t)-1) {
    return fail(182);
  }

  int aio_fd = open("/tmp/aio171", O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (aio_fd < 0 || write(aio_fd, "xyz", 3) != 3) {
    if (aio_fd >= 0) close(aio_fd);
    unlink("/tmp/aio171");
    return fail(184);
  }
  struct aiocb acb;
  memset(&acb, 0, sizeof(acb));
  char abuf[8];
  memset(abuf, 0, sizeof(abuf));
  acb.aio_fildes = aio_fd;
  acb.aio_buf = abuf;
  acb.aio_nbytes = 3;
  acb.aio_offset = 0;
  const struct aiocb* alist[1];
  struct timespec arel;
  arel.tv_sec = 1;
  arel.tv_nsec = 0;
  alist[0] = &acb;
  if (aio_read(&acb) != 0 || aio_suspend(alist, 1, &arel) != 0 ||
      aio_error(&acb) != 0 || aio_return(&acb) != 3 ||
      memcmp(abuf, "xyz", 3) != 0) {
    close(aio_fd);
    unlink("/tmp/aio171");
    return fail(184);
  }
  char qbyte = 'Q';
  memset(&acb, 0, sizeof(acb));
  acb.aio_fildes = aio_fd;
  acb.aio_buf = &qbyte;
  acb.aio_nbytes = 1;
  acb.aio_offset = 3;
  alist[0] = &acb;
  char gotq = 0;
  if (aio_write(&acb) != 0 || aio_suspend(alist, 1, &arel) != 0 ||
      aio_return(&acb) != 1 || pread(aio_fd, &gotq, 1, 3) != 1 || gotq != 'Q') {
    close(aio_fd);
    unlink("/tmp/aio171");
    return fail(184);
  }
  close(aio_fd);
  unlink("/tmp/aio171");

  /* IPv6 text, getaddrinfo, and ::1 UDP / TCP / echo. */
  unsigned char v6a[16];
  char v6text[INET6_ADDRSTRLEN];
  if (inet_pton(AF_INET6, "::1", v6a) != 1 ||
      inet_ntop(AF_INET6, v6a, v6text, sizeof(v6text)) == NULL ||
      strcmp(v6text, "::1") != 0 ||
      inet_pton(AF_INET6, "2001:db8::1", v6a) != 1 ||
      inet_ntop(AF_INET6, v6a, v6text, sizeof(v6text)) == NULL ||
      strcmp(v6text, "2001:db8::1") != 0 ||
      inet_pton(AF_INET6, "::ffff:192.0.2.1", v6a) != 1 ||
      inet_ntop(AF_INET6, v6a, v6text, sizeof(v6text)) == NULL ||
      strcmp(v6text, "::ffff:192.0.2.1") != 0 ||
      inet_pton(AF_INET6, ":::1", v6a) == 1) {
    return fail(185);
  }
  struct addrinfo v6hints;
  struct addrinfo* v6res = NULL;
  memset(&v6hints, 0, sizeof(v6hints));
  v6hints.ai_family = AF_INET6;
  v6hints.ai_socktype = SOCK_DGRAM;
  if (getaddrinfo("::1", "80", &v6hints, &v6res) != 0 || v6res == NULL ||
      v6res->ai_family != AF_INET6) {
    freeaddrinfo(v6res);
    return fail(186);
  }
  struct sockaddr_in6* v6in = (struct sockaddr_in6*)v6res->ai_addr;
  if (ntohs(v6in->sin6_port) != 80 || v6in->sin6_addr.s6_addr[15] != 1) {
    freeaddrinfo(v6res);
    return fail(186);
  }
  freeaddrinfo(v6res);
  v6res = NULL;
  memset(&v6hints, 0, sizeof(v6hints));
  v6hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo("localhost", "echo", &v6hints, &v6res) != 0) {
    return fail(186);
  }
  int saw4 = 0;
  int saw6 = 0;
  struct addrinfo* v6it;
  for (v6it = v6res; v6it != NULL; v6it = v6it->ai_next) {
    if (v6it->ai_family == AF_INET) {
      struct sockaddr_in* in4 = (struct sockaddr_in*)v6it->ai_addr;
      if (ntohs(in4->sin_port) != 7) {
        freeaddrinfo(v6res);
        return fail(186);
      }
      saw4 = 1;
    }
    if (v6it->ai_family == AF_INET6) saw6 = 1;
  }
  freeaddrinfo(v6res);
  v6res = NULL;
  /* Early smoke reaches this before the NIC is configured, so the resolver
   * reports a temporary failure rather than a definitive NXDOMAIN. */
  int gai_rc = getaddrinfo("no.such.host", NULL, NULL, &v6res);
  if (!saw4 || !saw6 || (gai_rc != EAI_NONAME && gai_rc != EAI_AGAIN)) {
    freeaddrinfo(v6res);
    return fail(186);
  }
  int u6 = socket(AF_INET6, SOCK_DGRAM, 0);
  struct sockaddr_in6 me6;
  memset(&me6, 0, sizeof(me6));
  me6.sin6_family = AF_INET6;
  inet_pton(AF_INET6, "::1", &me6.sin6_addr);
  if (u6 < 0 || bind(u6, (struct sockaddr*)&me6, sizeof(me6)) != 0) {
    if (u6 >= 0) close(u6);
    return fail(187);
  }
  socklen_t me6len = sizeof(me6);
  if (getsockname(u6, (struct sockaddr*)&me6, &me6len) != 0 ||
      me6.sin6_port == 0 ||
      sendto(u6, "hi", 2, 0, (struct sockaddr*)&me6, sizeof(me6)) != 2) {
    close(u6);
    return fail(187);
  }
  char u6buf[8];
  struct sockaddr_in6 from6;
  socklen_t from6len = sizeof(from6);
  memset(&from6, 0, sizeof(from6));
  if (recvfrom(u6, u6buf, sizeof(u6buf), 0, (struct sockaddr*)&from6,
               &from6len) != 2 ||
      memcmp(u6buf, "hi", 2) != 0 || from6.sin6_port != me6.sin6_port ||
      from6.sin6_addr.s6_addr[15] != 1) {
    close(u6);
    return fail(187);
  }
  close(u6);

  int l6 = socket(AF_INET6, SOCK_STREAM, 0);
  struct sockaddr_in6 la6;
  memset(&la6, 0, sizeof(la6));
  la6.sin6_family = AF_INET6;
  inet_pton(AF_INET6, "::1", &la6.sin6_addr);
  if (l6 < 0 || bind(l6, (struct sockaddr*)&la6, sizeof(la6)) != 0 ||
      listen(l6, 1) != 0) {
    if (l6 >= 0) close(l6);
    return fail(188);
  }
  socklen_t la6len = sizeof(la6);
  int c6 = socket(AF_INET6, SOCK_STREAM, 0);
  if (getsockname(l6, (struct sockaddr*)&la6, &la6len) != 0 || c6 < 0 ||
      connect(c6, (struct sockaddr*)&la6, sizeof(la6)) != 0) {
    if (c6 >= 0) close(c6);
    close(l6);
    return fail(188);
  }
  int a6 = accept(l6, NULL, NULL);
  char z6 = 0;
  if (a6 < 0 || write(c6, "Z", 1) != 1 || read(a6, &z6, 1) != 1 || z6 != 'Z') {
    if (a6 >= 0) close(a6);
    close(c6);
    close(l6);
    return fail(188);
  }
  close(a6);
  close(c6);
  close(l6);

  unsigned char loop6[16];
  memset(loop6, 0, sizeof(loop6));
  loop6[15] = 1;
  if (daveos_ping6(loop6, 1000) != 0) return fail(189);

  int c173 = check_173();
  if (c173 != 0) return c173;
  int c174 = check_174();
  if (c174 != 0) return c174;
  int c175 = check_175();
  if (c175 != 0) return c175;
  int c176 = check_176();
  if (c176 != 0) return c176;
  int c177 = check_177();
  if (c177 != 0) return c177;
  int c178 = check_178();
  if (c178 != 0) return c178;
  int c181 = check_181();
  if (c181 != 0) return c181;
  int c182 = check_182();
  if (c182 != 0) return c182;
  int c183 = check_183();
  if (c183 != 0) return c183;
  int c_sigio = check_sigio();
  if (c_sigio != 0) return c_sigio;
  int c_pidfd = check_pidfd_getfd();
  if (c_pidfd != 0) return c_pidfd;
  int c_pidfds = check_pidfd_getfds();
  if (c_pidfds != 0) return c_pidfds;
  int c186 = check_186();
  if (c186 != 0) return c186;
  int c184 = check_184();
  if (c184 != 0) return c184;
  int c184b = check_184b();
  if (c184b != 0) return c184b;
  int c234 = check_234();
  if (c234 != 0) return c234;
  int c283 = check_283();
  if (c283 != 0) return c283;

  const char ok[] = "threads ok\n";
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(8);
  }
  return 0;
}
