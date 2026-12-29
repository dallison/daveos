/*
 * USB mass-storage smoke: load usb_storage.ko → /dev/sda → MBR partition →
 * R/W /dev/sda1 → unload.
 */
#include <davecc_daveos_syscalls.h>
#include <fcntl.h>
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

}  // namespace

int main() {
  /* Safety builds link usb_storage in and refuse init_module. The disk is
   * already published as /dev/sda once xHCI has enumerated it. */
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
  } else if (init_module("/lib/modules/usb_storage.ko") != 0) {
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
  if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < 4096) {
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
