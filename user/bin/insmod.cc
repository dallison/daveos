#include <davecc_daveos_syscalls.h>
#include <stdio.h>

int main(int argc, char** argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: insmod <path.ko>\n");
    return 1;
  }
  if (init_module(argv[1]) != 0) {
    fprintf(stderr, "insmod: failed\n");
    return 1;
  }
  return 0;
}
