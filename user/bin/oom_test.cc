// OOM killer and /proc/<pid>/oom_score* end-to-end test (TODO 360).
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

int main() {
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
  printf("OOM-TEST-PASS\n");
  return 0;
}
