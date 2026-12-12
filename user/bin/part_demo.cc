/*
 * Partition smoke: MBR on /dev/ramdisk, rescan, read/write partition 1.
 */
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

int fail(int code) {
  char msg[] = "part_demo fail 00\n";
  msg[15] = static_cast<char>('0' + (code / 10) % 10);
  msg[16] = static_cast<char>('0' + code % 10);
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
  const char* disk = "/dev/ramdisk";
  int fd = open(disk, O_RDWR);
  if (fd < 0) {
    return fail(1);
  }
  unsigned long long bytes = 0;
  if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < 4096) {
    return fail(2);
  }
  uint32_t sectors = static_cast<uint32_t>(bytes / 512);
  uint8_t mbr[512];
  memset(mbr, 0, sizeof(mbr));
  mbr[510] = 0x55;
  mbr[511] = 0xaa;
  uint8_t* e = mbr + 446;
  e[4] = 0x83;
  put_le32(e + 8, 1);
  put_le32(e + 12, sectors - 1);
  if (lseek(fd, 0, SEEK_SET) != 0 || !write_all(fd, mbr, sizeof(mbr))) {
    return fail(3);
  }
  if (ioctl(fd, BLKRRPART, 0) != 0) {
    return fail(4);
  }
  close(fd);

  int p1 = open("/dev/ramdisk1", O_RDWR);
  if (p1 < 0) {
    return fail(5);
  }
  unsigned long long pbytes = 0;
  if (ioctl(p1, BLKGETSIZE64, &pbytes) != 0 || pbytes != bytes - 512) {
    return fail(6);
  }
  char marker[512];
  memset(marker, 0, sizeof(marker));
  memcpy(marker, "daveos-part", 11);
  if (lseek(p1, 0, SEEK_SET) != 0 || !write_all(p1, marker, sizeof(marker))) {
    return fail(7);
  }
  char back[512];
  memset(back, 0, sizeof(back));
  if (lseek(p1, 0, SEEK_SET) != 0 || !read_all(p1, back, sizeof(back))) {
    return fail(8);
  }
  if (memcmp(back, marker, 11) != 0) {
    return fail(9);
  }
  close(p1);

  /* Whole-disk MBR still shows the table via fdisk -l path: reopen and
   * BLKRRPART is idempotent. */
  fd = open(disk, O_RDONLY);
  if (fd < 0) {
    return fail(10);
  }
  if (ioctl(fd, BLKRRPART, 0) != 0) {
    return fail(11);
  }
  close(fd);
  if (open("/dev/ramdisk1", O_RDONLY) < 0) {
    return fail(12);
  }

  const char ok[] = "part ok\n";
  write(1, ok, sizeof(ok) - 1);
  return 0;
}
