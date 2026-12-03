/*
 * /bin/mknod — create a FIFO or a device node.
 *
 *   mknod [-m mode] name p
 *   mknod [-m mode] name b|c|u major minor
 *
 * p     FIFO (named pipe). major and minor are not used.
 * b     block device
 * c, u  character device
 *
 * mode is octal and is masked by the process umask. The default is 0666.
 * A character or block device number is (major << 20) | minor. Built-in
 * nodes are major 0: console 1, ramdisk 2, tty 3, null 4, kmsg 5, ptmx 6.
 */
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cstring>
#include <print>

#include "fs_util.h"

namespace {

void usage() {
  std::println(stderr, "usage: mknod [-m mode] name p");
  std::println(stderr, "       mknod [-m mode] name b|c|u major minor");
}

mode_t parse_mode(const char* s) {
  char* end = nullptr;
  unsigned long v = std::strtoul(s, &end, 8);
  if (end == s || *end != '\0' || v > 07777) {
    return static_cast<mode_t>(-1);
  }
  return static_cast<mode_t>(v);
}

bool parse_u(const char* s, unsigned long max, unsigned long* out) {
  if (s == nullptr || s[0] == '\0') {
    return false;
  }
  char* end = nullptr;
  unsigned long v = std::strtoul(s, &end, 10);
  if (end == s || *end != '\0' || v > max) {
    return false;
  }
  *out = v;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  mode_t mode = 0666;
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
    const char* opt = argv[argi] + 1;
    if (opt[0] == '-' && opt[1] == '\0') {
      argi++;
      break;
    }
    if (opt[0] == '-' && opt[1] != '\0') {
      if (std::strcmp(argv[argi], "--help") == 0) {
        usage();
        return 0;
      }
      std::println(stderr, "mknod: unrecognized option '{}'", argv[argi]);
      usage();
      return 1;
    }
    for (; *opt != '\0'; opt++) {
      switch (*opt) {
        case 'm':
          if (opt[1] != '\0') {
            mode_t m = parse_mode(opt + 1);
            if (m == static_cast<mode_t>(-1)) {
              std::println(stderr, "mknod: invalid mode '{}'", opt + 1);
              return 1;
            }
            mode = m;
            opt += std::strlen(opt) - 1;
          } else {
            if (argi + 1 >= argc) {
              std::println(stderr, "mknod: option requires an argument -- m");
              return 1;
            }
            mode_t m = parse_mode(argv[++argi]);
            if (m == static_cast<mode_t>(-1)) {
              std::println(stderr, "mknod: invalid mode '{}'", argv[argi]);
              return 1;
            }
            mode = m;
          }
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println(stderr, "mknod: invalid option -- '{}'", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  if (argi + 1 >= argc) {
    usage();
    return 1;
  }
  const char* name = argv[argi++];
  const char* type = argv[argi++];
  if (type[0] == '\0' || type[1] != '\0') {
    std::println(stderr, "mknod: invalid device type '{}'", type);
    usage();
    return 1;
  }

  mode_t kind = 0;
  dev_t dev = 0;
  switch (type[0]) {
    case 'p':
      if (argi != argc) {
        usage();
        return 1;
      }
      kind = S_IFIFO;
      break;
    case 'b':
    case 'c':
    case 'u': {
      if (argi + 2 != argc) {
        usage();
        return 1;
      }
      unsigned long maj = 0;
      unsigned long min = 0;
      if (!parse_u(argv[argi], 0xfffu, &maj) ||
          !parse_u(argv[argi + 1], 0xfffffu, &min)) {
        std::println(stderr, "mknod: invalid major or minor");
        return 1;
      }
      dev = makedev(maj, min);
      kind = type[0] == 'b' ? S_IFBLK : S_IFCHR;
      break;
    }
    default:
      std::println(stderr, "mknod: invalid device type '{}'", type);
      usage();
      return 1;
  }

  if (mknod(name, kind | mode, dev) != 0) {
    return fsutil::fail("mknod", name);
  }
  return 0;
}
