/*
 * POSIX shm + MAP_SHARED smoke: parent/child share /dev/shm object.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(int code) {
  char buf[32];
  const char* msg = "shm_demo fail ";
  write(1, msg, strlen(msg));
  /* tiny decimal */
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
  const char* name = "/daveos_shm";
  (void)shm_unlink(name);

  int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (fd < 0) {
    return fail(1);
  }
  if (ftruncate(fd, 4096) != 0) {
    return fail(2);
  }

  void* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    return fail(3);
  }
  strcpy((char*)p, "parent");

  pid_t child = fork();
  if (child < 0) {
    return fail(4);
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
    return fail(5);
  }
  if (st != 0) {
    return fail(6);
  }
  if (strcmp((char*)p, "child") != 0) {
    return fail(7);
  }

  if (munmap(p, 4096) != 0) {
    return fail(8);
  }
  close(fd);
  if (shm_unlink(name) != 0) {
    return fail(9);
  }

  const char ok[] = "shm ok\n";
  write(1, ok, sizeof(ok) - 1);
  return 0;
}
