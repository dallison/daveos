/*
 * /sbin/umount — detach a filesystem from a mount point.
 *
 *   umount target
 */
#include <davecc_daveos_syscalls.h>

#include <cstdio>
#include <cstring>
#include <print>

namespace {

void usage() { std::println(stderr, "usage: umount target"); }

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && (std::strcmp(argv[1], "-h") == 0 ||
                    std::strcmp(argv[1], "--help") == 0)) {
    usage();
    return 0;
  }
  if (argc != 2) {
    usage();
    return 1;
  }
  if (umount2(argv[1], 0) != 0) {
    std::println(stderr, "umount: failed");
    return 1;
  }
  return 0;
}
