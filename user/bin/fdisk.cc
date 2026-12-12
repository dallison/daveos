/*
 * /bin/fdisk — list or create a DOS/MBR primary partition.
 *
 *   fdisk -l DEVICE
 *   fdisk --new DEVICE   # one Linux (0x83) primary from LBA 1 to end
 */
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <print>
#include <string_view>

namespace {

constexpr uint32_t kSector = 512;

void usage() {
  std::println(stderr, "usage: fdisk -l DEVICE | fdisk --new DEVICE");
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

uint32_t le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void put_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

int list_dev(const char* path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    std::println(stderr, "fdisk: open {}: {}", path, strerror(errno));
    return 1;
  }
  unsigned long long bytes = 0;
  if (ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
    std::println(stderr, "fdisk: BLKGETSIZE64 failed");
    close(fd);
    return 1;
  }
  unsigned long long sectors = bytes / kSector;
  std::println("Disk {}: {} bytes, {} sectors", path, bytes, sectors);

  uint8_t mbr[kSector];
  if (lseek(fd, 0, SEEK_SET) != 0 || !read_all(fd, mbr, sizeof(mbr))) {
    std::println(stderr, "fdisk: read MBR failed");
    close(fd);
    return 1;
  }
  close(fd);
  if (mbr[510] != 0x55 || mbr[511] != 0xaa) {
    std::println("No DOS partition table");
    return 0;
  }
  std::println("Boot Start     End Sectors Id Type");
  for (int i = 0; i < 4; i++) {
    const uint8_t* e = mbr + 446 + i * 16;
    uint8_t type = e[4];
    uint32_t start = le32(e + 8);
    uint32_t count = le32(e + 12);
    if (type == 0 || count == 0) {
      continue;
    }
    char name[64];
    snprintf(name, sizeof(name), "%s%d", path, i + 1);
    std::println("{} {} {:8u} {:8u} {:8u} {:02x} Linux", name,
                 (e[0] & 0x80) ? '*' : ' ', start, start + count - 1, count,
                 type);
  }
  return 0;
}

int new_primary(const char* path) {
  int fd = open(path, O_RDWR);
  if (fd < 0) {
    std::println(stderr, "fdisk: open {}: {}", path, strerror(errno));
    return 1;
  }
  unsigned long long bytes = 0;
  if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < 2ull * kSector) {
    std::println(stderr, "fdisk: disk too small or BLKGETSIZE64 failed");
    close(fd);
    return 1;
  }
  uint32_t sectors = static_cast<uint32_t>(bytes / kSector);
  uint8_t mbr[kSector];
  memset(mbr, 0, sizeof(mbr));
  mbr[510] = 0x55;
  mbr[511] = 0xaa;
  uint8_t* e = mbr + 446;
  e[0] = 0x00; /* not bootable */
  e[4] = 0x83; /* Linux */
  put_le32(e + 8, 1);
  put_le32(e + 12, sectors - 1);
  if (lseek(fd, 0, SEEK_SET) != 0 || !write_all(fd, mbr, sizeof(mbr))) {
    std::println(stderr, "fdisk: write MBR failed");
    close(fd);
    return 1;
  }
  if (ioctl(fd, BLKRRPART, 0) != 0) {
    std::println(stderr, "fdisk: BLKRRPART failed");
    close(fd);
    return 1;
  }
  close(fd);
  std::println("Created primary partition 1 on {} (LBA 1..{})", path,
               sectors - 1);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 3 && std::string_view(argv[1]) == "-l") {
    return list_dev(argv[2]);
  }
  if (argc == 3 && std::string_view(argv[1]) == "--new") {
    return new_primary(argv[2]);
  }
  usage();
  return 1;
}
