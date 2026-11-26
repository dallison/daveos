#include <davecc_daveos_syscalls.h>
#include <stdio.h>

int main(int argc, char** argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: rmmod <name>\n");
    return 1;
  }
  if (delete_module(argv[1]) != 0) {
    fprintf(stderr, "rmmod: failed\n");
    return 1;
  }
  return 0;
}
