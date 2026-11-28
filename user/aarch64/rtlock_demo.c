/*
 * RT memory lock smoke: mlockall prefaults + disables stack growth / COW.
 * After MCL_CURRENT|MCL_FUTURE, a deep stack touch and a COW write after
 * fork must not take demand paths (parent stays RT-safe; child inherits).
 */
#include <davecc_daveos_syscalls.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(int code) {
  printf("rtlock FAIL %d\n", code);
  _exit(code);
  return code;
}

int main(void) {
  /* Anonymous map: demand-zero until locked. */
  size_t len = 16u * 4096u;
  void* p = mmap(NULL, len, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    return fail(1);
  }
  ((volatile char*)p)[0] = 'a';

  if (mlock(p, len) != 0) {
    return fail(2);
  }

  /* Prefault stack + lock all current maps; no further grow/COW faults. */
  if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
    return fail(3);
  }

  /* Touch deep into the committed stack — must already be resident. */
  volatile char sink = 0;
  char buf[256 * 1024];
  for (size_t i = 0; i < sizeof(buf); i += 4096u) {
    buf[i] = (char)(i & 0xff);
    sink ^= buf[i];
  }
  (void)sink;

  /* Future anon maps are locked+populated. */
  void* q = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (q == MAP_FAILED) {
    return fail(4);
  }
  ((volatile char*)q)[0] = 'b';

  pid_t pid = fork();
  if (pid < 0) {
    return fail(5);
  }
  if (pid == 0) {
    /* Child: locked pages were eagerly copied; write must not COW-fault. */
    ((volatile char*)p)[0] = 'c';
    _exit(0);
  }
  int st = 0;
  if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    return fail(6);
  }
  if (((volatile char*)p)[0] != 'a') {
    return fail(7);
  }

  if (munlock(p, len) != 0) {
    return fail(8);
  }
  if (munlockall() != 0) {
    return fail(9);
  }

  printf("rtlock ok\n");
  return 0;
}
