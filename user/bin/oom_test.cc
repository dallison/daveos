// OOM killer and /proc/<pid>/oom_score* end-to-end test (TODO 360).
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool write_text(const char* path, const char* text) {
  int fd = open(path, O_WRONLY);
  if (fd < 0) return false;
  ssize_t n = write(fd, text, strlen(text));
  close(fd);
  return n == static_cast<ssize_t>(strlen(text));
}

static bool read_int(const char* path, int* out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  char buf[32]{};
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return false;
  *out = atoi(buf);
  return true;
}

constexpr size_t kPage = 4096;
constexpr size_t kMiB = 1024 * 1024;

static long mem_free_kb() {
  FILE* f = fopen("/proc/meminfo", "r");
  if (f == nullptr) return -1;
  char line[128];
  long kb = -1;
  while (kb < 0 && fgets(line, sizeof(line), f) != nullptr) {
    (void)sscanf(line, "MemFree: %ld", &kb);
  }
  fclose(f);
  return kb;
}

static bool take(size_t bytes) {
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) return false;
  for (size_t off = 0; off < bytes; off += kPage) {
    static_cast<volatile char*>(p)[off] = 1;
  }
  return true;
}

[[noreturn]] static void hog_forever() {
  while (take(8 * kMiB)) {
  }
  _exit(2);
}

static bool killed(pid_t pid) {
  int status = 0;
  return waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
         WTERMSIG(status) == SIGKILL;
}

static bool exited_ok(pid_t pid) {
  int status = 0;
  return waitpid(pid, &status, 0) == pid && status == 0;
}

// Fork a preferred victim that leaves about 6 MiB free, then waits. The
// kernel reserve is at most 4 MiB; the rest keeps background work from
// triggering the kill before the test does.
static pid_t fill_memory() {
  int ready[2];
  if (pipe(ready) != 0) return -1;
  pid_t pid = fork();
  if (pid == 0) {
    (void)write_text("/proc/self/oom_score_adj", "1000");
    for (;;) {
      long spare = mem_free_kb() - 6144;
      if (spare < 64) break;
      if (!take(spare > 16384 ? 8 * kMiB : 64 * 1024)) _exit(2);
    }
    (void)write(ready[1], "r", 1);
    for (;;) pause();
  }
  close(ready[1]);
  char c = 0;
  bool ok = pid > 0 && read(ready[0], &c, 1) == 1;
  close(ready[0]);
  return ok ? pid : -1;
}

static int find_driver(const char* name) {
  DIR* d = opendir("/proc");
  if (d == nullptr) return -1;
  int found = -1;
  while (dirent* e = readdir(d)) {
    if (!isdigit(static_cast<unsigned char>(e->d_name[0]))) continue;
    char path[300];
    snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
    FILE* f = fopen(path, "r");
    if (f == nullptr) continue;
    char comm[64]{};
    if (fgets(comm, sizeof(comm), f) != nullptr) {
      comm[strcspn(comm, "\n")] = 0;
      if (strcmp(comm, name) == 0) found = atoi(e->d_name);
    }
    fclose(f);
  }
  closedir(d);
  return found;
}

static bool test_inherit() {
  pid_t pid = fork();
  if (pid == 0) {
    if (!write_text("/proc/self/oom_score_adj", "300")) _exit(1);
    pid_t inner = fork();
    if (inner == 0) {
      int adj = 0;
      _exit(read_int("/proc/self/oom_score_adj", &adj) && adj == 300 ? 0 : 1);
    }
    _exit(inner > 0 && exited_ok(inner) ? 0 : 1);
  }
  return pid > 0 && exited_ok(pid);
}

static bool test_shared_mmap() {
  pid_t hog = fill_memory();
  if (hog < 0) return false;
  constexpr size_t kLen = 32 * kMiB;
  void* p = mmap(nullptr, kLen, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    printf("shared mmap errno=%d\n", errno);
    return false;
  }
  for (size_t off = 0; off < kLen; off += kPage) {
    static_cast<volatile char*>(p)[off] = 1;
  }
  munmap(p, kLen);
  return killed(hog);
}

// Start processes that stay alive until fork, exec or a fault has to reclaim.
// None of them may fail.
static bool test_exec() {
  pid_t hog = fill_memory();
  if (hog < 0) return false;
  int hold[2];
  int up[2];
  if (pipe(hold) != 0 || pipe(up) != 0) return false;
  pid_t pids[200];
  int n = 0;
  bool ok = true;
  bool hog_gone = false;
  while (ok && !hog_gone && n < 200) {
    pid_t pid = fork();
    if (pid == 0) {
      dup2(hold[0], 0);
      dup2(up[1], 1);
      close(hold[1]);
      execl("/bin/oom_test", "oom_test", "exec-child", nullptr);
      _exit(4);
    }
    char c = 0;
    if (pid > 0) pids[n++] = pid;
    ok = pid > 0 && read(up[0], &c, 1) == 1;
    int status = 0;
    hog_gone = waitpid(hog, &status, WNOHANG) == hog;
  }
  if (!ok) printf("exec round %d errno=%d\n", n, errno);
  if (!hog_gone) {
    printf("%d processes did not use up memory\n", n);
    ok = false;
  }
  close(hold[1]);
  for (int i = 0; i < n; ++i) ok = exited_ok(pids[i]) && ok;
  close(hold[0]);
  close(up[0]);
  close(up[1]);
  return ok;
}

static bool test_read() {
  constexpr size_t kBuf = 512 * 1024;
  int fd = memfd_create("zeros", 0);
  if (fd < 0 || ftruncate(fd, kBuf) != 0) {
    printf("memfd errno=%d\n", errno);
    return false;
  }
  pid_t hog = fill_memory();
  if (hog < 0) {
    printf("fill_memory errno=%d\n", errno);
    return false;
  }
  for (int i = 0; i < 40; ++i) {
    void* p = mmap(nullptr, kBuf, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
      printf("mmap round %d errno=%d\n", i, errno);
      return false;
    }
    ssize_t n = pread(fd, p, kBuf, 0);
    if (n != static_cast<ssize_t>(kBuf)) {
      printf("read round %d returned %zd errno=%d\n", i, n, errno);
      return false;
    }
  }
  close(fd);
  return killed(hog);
}

static bool test_stopped() {
  pid_t hog = fill_memory();
  if (hog < 0 || kill(hog, SIGSTOP) != 0) return false;
  int status = 0;
  if (waitpid(hog, &status, WUNTRACED) != hog || !WIFSTOPPED(status)) return false;
  return take(32 * kMiB) && killed(hog);
}

static int vfork_hog(void*) {
  hog_forever();
}

static bool test_clone_vm() {
  int alive[2];
  if (pipe(alive) != 0) return false;
  pid_t pid = fork();
  if (pid == 0) {
    (void)write_text("/proc/self/oom_score_adj", "1000");
    static char stack[65536] __attribute__((aligned(16)));
    // The parent waits in vfork while the child fills their shared memory.
    // Killing only one of them would free nothing.
    (void)clone(vfork_hog, stack + sizeof(stack),
                CLONE_VM | CLONE_VFORK | SIGCHLD, nullptr);
    _exit(3);
  }
  close(alive[1]);
  bool ok = pid > 0 && killed(pid);
  // End of file means both are gone, since each holds the write end.
  char c;
  ok = read(alive[0], &c, 1) == 0 && ok;
  close(alive[0]);
  return ok;
}

static bool test_cgroup() {
  constexpr const char* kDir = "/sys/fs/cgroup/oomtest";
  (void)write_text("/sys/fs/cgroup/cgroup.subtree_control", "+memory");
  if (mkdir(kDir, 0755) != 0) {
    printf("mkdir %s errno=%d\n", kDir, errno);
    return false;
  }
  pid_t pid = fork();
  if (pid == 0) {
    char me[16];
    snprintf(me, sizeof(me), "%d", getpid());
    if (!write_text("/sys/fs/cgroup/oomtest/cgroup.procs", me)) _exit(3);
    (void)write_text("/proc/self/oom_score_adj", "1000");
    hog_forever();
  }
  if (pid < 0 || !killed(pid)) return false;
  char buf[256]{};
  int fd = open("/sys/fs/cgroup/oomtest/memory.events", O_RDONLY);
  if (fd < 0 || read(fd, buf, sizeof(buf) - 1) <= 0) return false;
  close(fd);
  rmdir(kDir);
  if (strstr(buf, "oom_kill 1\n") == nullptr) {
    printf("memory.events: %s\n", buf);
    return false;
  }
  return true;
}

// With every process protected, the one that needs the memory has to go.
static bool test_no_victim() {
  DIR* d = opendir("/proc");
  if (d == nullptr) return false;
  while (dirent* e = readdir(d)) {
    if (!isdigit(static_cast<unsigned char>(e->d_name[0]))) continue;
    char path[300];
    snprintf(path, sizeof(path), "/proc/%s/oom_score_adj", e->d_name);
    (void)write_text(path, "-1000");
  }
  closedir(d);
  pid_t pid = fork();
  if (pid == 0) hog_forever();
  return pid > 0 && killed(pid);
}

int main(int argc, char** argv) {
  if (argc > 1 && strcmp(argv[1], "exec-child") == 0) {
    char c;
    return write(1, "u", 1) == 1 && read(0, &c, 1) == 0 ? 0 : 1;
  }
  setvbuf(stdout, nullptr, _IONBF, 0);
  int adj = 9999;
  int score = -1;
  if (!read_int("/proc/self/oom_score_adj", &adj) || adj != 0) {
    printf("FAIL: initial oom_score_adj=%d\n", adj);
    return 1;
  }
  if (!read_int("/proc/self/oom_score", &score) || score < 1) {
    printf("FAIL: initial oom_score=%d\n", score);
    return 1;
  }
  if (write_text("/proc/self/oom_score_adj", "2000")) {
    printf("FAIL: out-of-range oom_score_adj accepted\n");
    return 1;
  }
  if (geteuid() == 0) {
    if (!write_text("/proc/self/oom_score_adj", "-1000")) {
      printf("FAIL: root could not protect self with -1000 (errno=%d)\n", errno);
      return 1;
    }
    if (!read_int("/proc/self/oom_score", &score) || score != 0) {
      printf("FAIL: protected oom_score=%d (expected 0)\n", score);
      return 1;
    }
  } else {
    if (write_text("/proc/self/oom_score_adj", "-1000")) {
      printf("FAIL: non-root lowered oom_score_adj\n");
      return 1;
    }
  }

  pid_t pid = fork();
  if (pid < 0) {
    printf("FAIL: fork errno=%d\n", errno);
    return 1;
  }
  if (pid == 0) {
    // Make child killable and touch anonymous pages until OOM kills it.
    (void)write_text("/proc/self/oom_score_adj", "1000");
    constexpr size_t kChunk = 8u * 1024u * 1024u;
    for (;;) {
      void* p = mmap(nullptr, kChunk, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
        // Commit/map limit hit; keep touching stack to trigger fault OOM.
        volatile char pad[4096];
        pad[0] = 1;
        _exit(2);
      }
      volatile char* b = static_cast<volatile char*>(p);
      for (size_t off = 0; off < kChunk; off += 4096) {
        b[off] = static_cast<char>(off >> 12);
      }
    }
  }

  int status = 0;
  if (waitpid(pid, &status, 0) != pid) {
    printf("FAIL: waitpid errno=%d\n", errno);
    return 1;
  }
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
    printf("FAIL: child status=0x%x (expected SIGKILL)\n", status);
    return 1;
  }

  constexpr const char* kDrivers[] = {"ext4d", "virtioblkd", "netd"};
  int drivers[3];
  for (int i = 0; i < 3; ++i) {
    drivers[i] = find_driver(kDrivers[i]);
    if (drivers[i] < 0) {
      printf("note: %s is not running\n", kDrivers[i]);
      continue;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/oom_score", drivers[i]);
    if (!read_int(path, &score) || score != 0) {
      printf("FAIL: %s oom_score=%d\n", kDrivers[i], score);
      return 1;
    }
  }

  struct {
    const char* name;
    bool (*run)();
  } const tests[] = {
      {"inherit", test_inherit},   {"shared-mmap", test_shared_mmap},
      {"exec", test_exec},         {"read", test_read},
      {"stopped", test_stopped},   {"clone-vm", test_clone_vm},
      {"cgroup", test_cgroup},     {"no-victim", test_no_victim},
  };
  for (const auto& t : tests) {
    if (!t.run()) {
      printf("FAIL: %s\n", t.name);
      return 1;
    }
    printf("ok: %s\n", t.name);
  }
  for (int i = 0; i < 3; ++i) {
    if (find_driver(kDrivers[i]) != drivers[i]) {
      printf("FAIL: %s restarted\n", kDrivers[i]);
      return 1;
    }
  }
  printf("OOM-TEST-PASS\n");
  return 0;
}
