/*
 * USB mass-storage smoke: load usb_storage.ko → /dev/sda → MBR partition →
 * R/W /dev/sda1 → unload. "service" forbids module fallback; "restart PID"
 * tests a supervised driver on a disposable disk after the first pass.
 */
#include "kernel/dev/input_abi.h"

#include <davecc_daveos_syscalls.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

namespace {

int fail(int code) {
  char msg[] = "usb_demo fail 00\n";
  msg[14] = static_cast<char>('0' + (code / 10) % 10);
  msg[15] = static_cast<char>('0' + code % 10);
  write(1, msg, sizeof(msg) - 1);
  return 1;
}

bool write_all(int fd, const void* buf, size_t n) {
  auto* p = static_cast<const uint8_t*>(buf);
  size_t put = 0;
  while (put < n) {
    ssize_t w = write(fd, p + put, n - put);
    if (w <= 0) {
      return false;
    }
    put += static_cast<size_t>(w);
  }
  return true;
}

bool read_all(int fd, void* buf, size_t n) {
  auto* p = static_cast<uint8_t*>(buf);
  size_t got = 0;
  while (got < n) {
    ssize_t r = read(fd, p + got, n - got);
    if (r <= 0) {
      return false;
    }
    got += static_cast<size_t>(r);
  }
  return true;
}

void put_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

// QEMU injects 'a' after the storage driver has reclaimed the bulk endpoints.
int keyboard() {
  int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
  if (fd < 0) return fail(21);
  const char marker[] = "USB-TEST-KEYBOARD\n";
  write(1, marker, sizeof(marker) - 1);
  const uint16_t codes[] = {DAVEOS_KEY_HID(4), 'a', DAVEOS_KEY_HID(4)};
  for (int i = 0; i < 3; ++i) {
    pollfd p{fd, POLLIN, 0};
    DaveosInputEvent e{};
    if (poll(&p, 1, 1500) != 1 || read(fd, &e, sizeof(e)) != sizeof(e) ||
        e.type != DAVEOS_EV_KEY || e.code != codes[i] || e.value != (i != 2)) {
      close(fd);
      return fail(22 + i);
    }
  }
  close(fd);
  return 0;
}

int restart(pid_t pid, const char* cycle = nullptr) {
  if (!cycle && pid <= 1) return fail(12);
  int disk = open("/dev/sda", O_RDWR);
  int part = open("/dev/sda1", O_RDWR);
  if (disk < 0 || part < 0) return fail(13);
  // Keep the original slice open across both a rescan and a driver crash.
  if (ioctl(disk, BLKRRPART, 0) != 0) return fail(14);
  static uint8_t pattern[65 * 512];  // one full command plus a tail
  for (size_t i = 0; i < sizeof(pattern); ++i) {
    pattern[i] = static_cast<uint8_t>(i + (i >> 8));
  }
  if (lseek(part, 512, SEEK_SET) != 512 ||
      !write_all(part, pattern, sizeof(pattern)) ||
      ioctl(part, BLKFLSBUF, 0) != 0 || fsync(disk) != 0) return fail(15);
  if (cycle) {
    write(1, "USB-REMOVE-", 11);
    write(1, cycle, strlen(cycle));
    write(1, "\n", 1);
  } else if (kill(pid, SIGKILL) != 0) return fail(16);
  uint64_t size = 0;
  for (int i = 0; i < 300 && ioctl(disk, BLKGETSIZE64, &size) == 0; ++i) {
    usleep(10000);
  }
  if (ioctl(disk, BLKGETSIZE64, &size) != -1 || errno != EIO) return fail(17);
  if (cycle) {
    if (open("/dev/sda", O_RDONLY) >= 0) return fail(25);
    write(1, "USB-INSERT-", 11);
    write(1, cycle, strlen(cycle));
    write(1, "\n", 1);
  }
  int fresh = -1;
  for (int i = 0; i < 100 && fresh < 0; ++i) {
    fresh = open("/dev/sda1", O_RDONLY);
    if (fresh < 0) usleep(20000);
  }
  if (fresh < 0) return fail(18);
  static uint8_t back[sizeof(pattern)];
  if (read(part, back, 512) != -1 || errno != EIO ||
      write(disk, pattern, 512) != -1 || errno != EIO ||
      ioctl(disk, BLKRRPART, 0) != -1 || errno != EIO ||
      ioctl(part, BLKFLSBUF, 0) != -1 || errno != EIO) return fail(19);
  if (lseek(fresh, 512, SEEK_SET) != 512 || !read_all(fresh, back, sizeof(back)) ||
      memcmp(back, pattern, sizeof(back)) != 0) return fail(20);
  close(fresh);
  close(part);
  close(disk);
  const char ok[] = "usb restart ok\n";
  write(1, ok, sizeof(ok) - 1);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && strcmp(argv[1], "keyboard") == 0) return keyboard();
  if (argc == 3 && strcmp(argv[1], "restart") == 0) return restart(atoi(argv[2]));
  if (argc == 3 && strcmp(argv[1], "hotplug") == 0) return restart(0, argv[2]);
  bool service = argc == 2 && strcmp(argv[1], "service") == 0;
  if (argc != 1 && !service) return 2;
  /* Monolithic safety builds link usb_storage in and refuse init_module. */
  bool loaded = false;
  int probe = -1;
  for (int i = 0; i < 50 && probe < 0; i++) {
    probe = open("/dev/sda", O_RDWR);
    if (probe < 0) {
      usleep(20000);
    }
  }
  if (probe >= 0) {
    close(probe);
  } else if (service || init_module("/lib/modules/usb_storage.ko") != 0) {
    return fail(1);
  } else {
    loaded = true;
  }
  int fd = open("/dev/sda", O_RDWR);
  if (fd < 0) {
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(2);
  }
  unsigned long long bytes = 0;
  if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < 4096 ||
      (service && bytes != 16u * 1024u * 1024u)) {
    close(fd);
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(3);
  }
  uint32_t sectors = static_cast<uint32_t>(bytes / 512);

  /* One Linux primary covering LBA 1..end. */
  uint8_t mbr[512];
  memset(mbr, 0, sizeof(mbr));
  mbr[510] = 0x55;
  mbr[511] = 0xaa;
  uint8_t* e = mbr + 446;
  e[4] = 0x83;
  put_le32(e + 8, 1);
  put_le32(e + 12, sectors - 1);
  if (lseek(fd, 0, SEEK_SET) != 0 || !write_all(fd, mbr, sizeof(mbr))) {
    close(fd);
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(4);
  }
  if (ioctl(fd, BLKRRPART, 0) != 0) {
    close(fd);
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(5);
  }
  close(fd);

  int p1 = open("/dev/sda1", O_RDWR);
  if (p1 < 0) {
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(6);
  }
  unsigned long long pbytes = 0;
  if (ioctl(p1, BLKGETSIZE64, &pbytes) != 0 || pbytes != bytes - 512) {
    close(p1);
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(7);
  }
  char marker[512];
  memset(marker, 0, sizeof(marker));
  memcpy(marker, "daveos-usb", 10);
  if (lseek(p1, 0, SEEK_SET) != 0 || !write_all(p1, marker, sizeof(marker))) {
    close(p1);
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(8);
  }
  char back[512];
  memset(back, 0, sizeof(back));
  if (lseek(p1, 0, SEEK_SET) != 0 || !read_all(p1, back, sizeof(back))) {
    close(p1);
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(9);
  }
  if (memcmp(back, marker, 10) != 0) {
    close(p1);
    if (loaded) {
      (void)delete_module("usb_storage");
    }
    return fail(10);
  }
  close(p1);

  if (loaded && delete_module("usb_storage") != 0) {
    return fail(11);
  }

  const char ok[] = "usb ok\n";
  write(1, ok, sizeof(ok) - 1);
  return 0;
}
