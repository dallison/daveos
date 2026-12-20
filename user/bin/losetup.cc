/*
 * /sbin/losetup — bind a regular file to a loop device.
 *
 *   losetup -a
 *   losetup /dev/loopN file
 *   losetup -d /dev/loopN
 *
 * After attaching, mount the loop device:
 *
 *   losetup /dev/loop0 /tmp/root.sqfs
 *   mount -t squashfs /dev/loop0 /mnt
 *
 * `mount` of a regular file attaches a free loop automatically.
 */
#include <davecc_daveos_syscalls.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <print>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {

constexpr int kLoopMax = 4;
constexpr size_t kPathMax = 64;

void usage() {
  std::println(stderr, "usage: losetup -a");
  std::println(stderr, "       losetup /dev/loopN file");
  std::println(stderr, "       losetup -d /dev/loopN");
}

int loop_index(const char* path) {
  if (path == nullptr) {
    return -1;
  }
  const char* name = path;
  if (std::strncmp(path, "/dev/", 5) == 0) {
    name = path + 5;
  }
  if (std::strncmp(name, "loop", 4) != 0) {
    return -1;
  }
  const char* digits = name + 4;
  if (*digits < '0' || *digits > '9') {
    return -1;
  }
  int n = 0;
  while (*digits >= '0' && *digits <= '9') {
    n = n * 10 + (*digits - '0');
    if (n >= kLoopMax) {
      return -1;
    }
    digits++;
  }
  if (*digits != '\0') {
    return -1;
  }
  return n;
}

int open_loop(int index, int flags) {
  char path[16];
  std::snprintf(path, sizeof(path), "/dev/loop%d", index);
  int fd = open(path, flags);
  if (fd < 0) {
    std::println(stderr, "losetup: {}: {}", path, std::strerror(errno));
  }
  return fd;
}

int list_loops() {
  int found = 0;
  for (int i = 0; i < kLoopMax; i++) {
    int fd = open_loop(i, O_RDONLY);
    if (fd < 0) {
      return 1;
    }
    char path[kPathMax];
    std::memset(path, 0, sizeof(path));
    if (ioctl(fd, DAVEOS_LOOP_GET_PATH, path) != 0) {
      std::println(stderr, "losetup: /dev/loop{}: {}", i, std::strerror(errno));
      close(fd);
      return 1;
    }
    close(fd);
    if (path[0] != '\0') {
      std::println("/dev/loop{}: {}", i, path);
      found++;
    }
  }
  (void)found;
  return 0;
}

int attach_loop(const char* dev, const char* file) {
  int index = loop_index(dev);
  if (index < 0) {
    std::println(stderr, "losetup: {} is not a loop device", dev);
    return 1;
  }
  int fd = open_loop(index, O_RDWR);
  if (fd < 0) {
    return 1;
  }
  if (ioctl(fd, DAVEOS_LOOP_SET_PATH, const_cast<char*>(file)) != 0) {
    std::println(stderr, "losetup: {}: {}", file, std::strerror(errno));
    close(fd);
    return 1;
  }
  close(fd);
  return 0;
}

int detach_loop(const char* dev) {
  int index = loop_index(dev);
  if (index < 0) {
    std::println(stderr, "losetup: {} is not a loop device", dev);
    return 1;
  }
  int fd = open_loop(index, O_RDWR);
  if (fd < 0) {
    return 1;
  }
  if (ioctl(fd, DAVEOS_LOOP_CLR_FD, 0) != 0) {
    std::println(stderr, "losetup: {}: {}", dev, std::strerror(errno));
    close(fd);
    return 1;
  }
  close(fd);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::strcmp(argv[1], "-a") == 0) {
    return list_loops();
  }
  if (argc == 3 && std::strcmp(argv[1], "-d") == 0) {
    return detach_loop(argv[2]);
  }
  if (argc == 3 && argv[1][0] != '-') {
    return attach_loop(argv[1], argv[2]);
  }
  usage();
  return 1;
}
