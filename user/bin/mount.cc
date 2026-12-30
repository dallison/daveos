/*
 * /sbin/mount — list mounts, attach a filesystem, or apply /etc/fstab.
 *
 *   mount
 *   mount -a
 *   mount [-t type | --bind | -B] source target
 *
 * Types: omit/auto/ext4/squashfs/davefs (probe a block device or a regular
 * file, which is attached through a free loop device), tmpfs|ramfs,
 * proc, sysfs, cgroup2, bind via --bind|-B.
 *
 * /etc/fstab fields are device, mount point, type, options, dump, pass.
 * dump and pass are ignored. `noauto` is skipped. `bind` sets a bind mount.
 * Other options are ignored. A mount point that is already mounted is
 * left alone.
 */
#include <davecc_daveos_syscalls.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <print>
#include <unistd.h>

namespace {

constexpr const char* k_fstab = "/etc/fstab";

void usage() {
  std::println(stderr, "usage: mount");
  std::println(stderr, "       mount -a");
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

const char* skip_ws(const char* s) {
  while (*s == ' ' || *s == '\t') {
    s++;
  }
  return s;
}

enum class Field { None, Ok, TooLong };

Field take_field(const char*& s, char* out, size_t outlen) {
  s = skip_ws(s);
  if (*s == '\0' || *s == '#' || *s == '\n') {
    out[0] = '\0';
    return Field::None;
  }
  size_t n = 0;
  bool overflow = false;
  while (*s != '\0' && *s != ' ' && *s != '\t' && *s != '\n' && *s != '#') {
    if (n + 1 < outlen) {
      out[n++] = *s;
    } else {
      overflow = true;
    }
    s++;
  }
  out[n] = '\0';
  return overflow ? Field::TooLong : Field::Ok;
}

bool has_option(const char* opts, const char* name) {
  size_t nlen = std::strlen(name);
  const char* p = opts;
  while (*p != '\0') {
    const char* start = p;
    while (*p != '\0' && *p != ',') {
      p++;
    }
    if (static_cast<size_t>(p - start) == nlen &&
        std::memcmp(start, name, nlen) == 0) {
      return true;
    }
    if (*p == ',') {
      p++;
    }
  }
  return false;
}

bool already_mounted(const char* target) {
  daveos_mount_info rows[16];
  int n = daveos_getmounts(rows, 16);
  if (n < 0) {
    return false;
  }
  for (int i = 0; i < n; i++) {
    if (std::strcmp(rows[i].target, target) == 0) {
      return true;
    }
  }
  return false;
}

int mount_fstab() {
  int fd = open(k_fstab, O_RDONLY);
  if (fd < 0) {
    std::println(stderr, "mount: {}: {}", k_fstab, std::strerror(errno));
    return 1;
  }
  char buf[4096];
  size_t len = 0;
  while (len < sizeof(buf) - 1) {
    ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      std::println(stderr, "mount: {}: {}", k_fstab, std::strerror(errno));
      close(fd);
      return 1;
    }
    if (n == 0) {
      break;
    }
    len += static_cast<size_t>(n);
  }
  close(fd);
  if (len == sizeof(buf) - 1) {
    std::println(stderr, "mount: {}: file is too long", k_fstab);
    return 1;
  }
  buf[len] = '\0';

  int failed = 0;
  int line_no = 0;
  char* p = buf;
  while (*p != '\0') {
    char* line = p;
    while (*p != '\0' && *p != '\n') {
      p++;
    }
    if (*p == '\n') {
      *p++ = '\0';
    }
    line_no++;

    char spec[64];
    char file[64];
    char type[32];
    char opts[128];
    const char* s = line;
    Field spec_f = take_field(s, spec, sizeof(spec));
    if (spec_f == Field::None) {
      continue;
    }
    if (spec_f == Field::TooLong) {
      std::println(stderr, "mount: {}:{}: field is too long", k_fstab, line_no);
      failed = 1;
      continue;
    }
    Field file_f = take_field(s, file, sizeof(file));
    Field type_f = take_field(s, type, sizeof(type));
    if (file_f == Field::TooLong || type_f == Field::TooLong) {
      std::println(stderr, "mount: {}:{}: field is too long", k_fstab, line_no);
      failed = 1;
      continue;
    }
    if (file_f != Field::Ok || type_f != Field::Ok) {
      std::println(stderr,
                   "mount: {}:{}: need a device, mount point, and type",
                   k_fstab, line_no);
      failed = 1;
      continue;
    }
    Field opt_f = take_field(s, opts, sizeof(opts));
    if (opt_f == Field::TooLong) {
      std::println(stderr, "mount: {}:{}: field is too long", k_fstab, line_no);
      failed = 1;
      continue;
    }
    if (opt_f == Field::None) {
      opts[0] = '\0';
    }
    char ignored[32];
    if (take_field(s, ignored, sizeof(ignored)) == Field::TooLong ||
        take_field(s, ignored, sizeof(ignored)) == Field::TooLong) {
      std::println(stderr, "mount: {}:{}: field is too long", k_fstab, line_no);
      failed = 1;
      continue;
    }
    if (take_field(s, ignored, sizeof(ignored)) != Field::None) {
      std::println(stderr, "mount: {}:{}: too many fields", k_fstab, line_no);
      failed = 1;
      continue;
    }

    if (has_option(opts, "noauto")) {
      continue;
    }
    if (already_mounted(file)) {
      continue;
    }
    unsigned long flags = 0;
    const char* fstype = type;
    if (has_option(opts, "bind") || std::strcmp(type, "bind") == 0) {
      flags |= MS_BIND;
    }
    if (mount(spec, file, fstype, flags, nullptr) != 0) {
      if (errno == EEXIST) {
        continue;
      }
      std::println(stderr, "mount: {} on {}: {}", spec, file,
                   std::strerror(errno));
      failed = 1;
    }
  }
  return failed;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc <= 1) {
    return list_mounts();
  }

  const char* type = nullptr;
  unsigned long flags = 0;
  bool all = false;
  int i = 1;
  while (i < argc && argv[i][0] == '-') {
    if (std::strcmp(argv[i], "-a") == 0) {
      all = true;
      i += 1;
    } else if (std::strcmp(argv[i], "-t") == 0) {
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
  if (all) {
    if (type != nullptr || flags != 0 || i != argc) {
      usage();
      return 1;
    }
    return mount_fstab();
  }
  if (i + 2 != argc) {
    usage();
    return 1;
  }
  if (mount(argv[i], argv[i + 1], type, flags, nullptr) != 0) {
    std::println(stderr, "mount: {} on {}: {}", argv[i], argv[i + 1],
                 std::strerror(errno));
    return 1;
  }
  return 0;
}
