/*
 * /sbin/mount — list mounts or attach a filesystem.
 *
 *   mount
 *   mount [-t type | --bind | -B] source target
 *
 * Types: omit/auto/ext4/davefs (probe block device), tmpfs|ramfs,
 * bind via --bind|-B.
 */
#include <davecc_daveos_syscalls.h>

#include <cstdio>
#include <cstring>
#include <print>

namespace {

void usage() {
  std::println(stderr, "usage: mount");
  std::println(stderr, "       mount [-t type|--bind|-B] source target");
}

int list_mounts() {
  daveos_mount_info rows[16];
  int n = daveos_getmounts(rows, 16);
  if (n < 0) {
    std::println(stderr, "mount: getmounts failed");
    return 1;
  }
  for (int i = 0; i < n; i++) {
    std::println("{} on {} type {}", rows[i].source, rows[i].target,
                 rows[i].fstype);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc <= 1) {
    return list_mounts();
  }

  const char* type = nullptr;
  unsigned long flags = 0;
  int i = 1;
  while (i < argc && argv[i][0] == '-') {
    if (std::strcmp(argv[i], "-t") == 0) {
      if (i + 1 >= argc) {
        std::println(stderr, "mount: -t needs a type");
        return 1;
      }
      type = argv[i + 1];
      i += 2;
    } else if (std::strcmp(argv[i], "--bind") == 0 ||
               std::strcmp(argv[i], "-B") == 0) {
      flags |= MS_BIND;
      i += 1;
    } else if (std::strcmp(argv[i], "-h") == 0 ||
               std::strcmp(argv[i], "--help") == 0) {
      usage();
      return 0;
    } else {
      std::println(stderr, "mount: unknown option {}", argv[i]);
      usage();
      return 1;
    }
  }
  if (i + 2 != argc) {
    usage();
    return 1;
  }
  if (mount(argv[i], argv[i + 1], type, flags, nullptr) != 0) {
    std::println(stderr, "mount: failed");
    return 1;
  }
  return 0;
}
