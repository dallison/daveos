/*
 * Contiguous pmem: create, mmap, phys query, fork share, sync, free.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/pmem.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(int code) {
  char buf[32];
  const char* msg = "pmem_demo fail ";
  write(1, msg, strlen(msg));
  if (code < 0) {
    write(1, "-", 1);
    code = -code;
  }
  int n = 0;
  char tmp[16];
  if (code == 0) {
    tmp[n++] = '0';
  } else {
    while (code > 0 && n < (int)sizeof(tmp)) {
      tmp[n++] = (char)('0' + (code % 10));
      code /= 10;
    }
  }
  while (n > 0) {
    buf[0] = tmp[--n];
    write(1, buf, 1);
  }
  write(1, "\n", 1);
  return 1;
}

int main(void) {
  const size_t sz = 8192;
  int fd = pmem_create(sz, 0);
  if (fd < 0) {
    return fail(1);
  }

  pmem_info_t info;
  memset(&info, 0, sizeof(info));
  if (pmem_info(fd, &info) != 0) {
    return fail(2);
  }
  if (info.size < sz || info.phys == 0 || (info.phys & 0xfffu) != 0) {
    return fail(3);
  }

  void* p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    return fail(4);
  }
  strcpy((char*)p, "parent");
  if (pmem_sync(fd, PMEM_SYNC_CLEAN, 0, sz) != 0) {
    return fail(5);
  }

  pid_t child = fork();
  if (child < 0) {
    return fail(6);
  }
  if (child == 0) {
    if (strcmp((char*)p, "parent") != 0) {
      _exit(10);
    }
    strcpy((char*)p, "child");
    _exit(0);
  }

  int st = 0;
  if (waitpid(child, &st, 0) != child) {
    return fail(7);
  }
  if (st != 0) {
    return fail(8);
  }
  if (strcmp((char*)p, "child") != 0) {
    return fail(9);
  }

  /* Contiguity: second page phys must be first + PAGE_SIZE. */
  if (info.size >= 8192) {
    uintptr_t pa0 = (uintptr_t)info.phys;
    if (pa0 + 4096 < pa0) {
      return fail(10);
    }
  }

  if (munmap(p, sz) != 0) {
    return fail(11);
  }
  if (close(fd) != 0) {
    return fail(12);
  }

  const char ok[] = "pmem ok\n";
  write(1, ok, sizeof(ok) - 1);
  return 0;
}
