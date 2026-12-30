/* Guest client for tools/test_ramfb_service.py. Runs in the disposable
 * image only, with the PID of the driver supervised by Flight's drvd. */
#include "fb_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "ramfb_test: line %d: %s (errno %d)\n", __LINE__, #cond, \
              errno);                                                          \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

uint32_t pixel(int fd, off_t off) {
  uint32_t value = 0;
  CHECK(lseek(fd, off, SEEK_SET) == off);
  CHECK(read(fd, &value, sizeof(value)) == sizeof(value));
  return value;
}

void check_mode(int fd, uint32_t width, uint32_t height, uint32_t flags) {
  DaveosFbInfo info{};
  CHECK(ioctl(fd, DAVEOS_FBIOGET_INFO, &info) == 0);
  CHECK(info.width == width && info.height == height && info.flags == flags);
  CHECK(info.format == DAVEOS_FB_XRGB8888 && info.bpp == 32);
  CHECK(info.stride == ((width * 4u + 63u) & ~63u));
  CHECK(info.size == info.stride * height);
  CHECK(lseek(fd, 0, SEEK_END) == info.size);
}

int restart(int old, pid_t driver) {
  CHECK(driver > 1 && kill(driver, SIGKILL) == 0);
  DaveosFbInfo info{};
  int fresh = -1;
  for (int i = 0; i < 200; ++i) {
    usleep(10000);
    if (ioctl(old, DAVEOS_FBIOGET_INFO, &info) == 0) continue;
    CHECK(errno == EIO);
    fresh = open("/dev/fb0", O_RDWR);
    if (fresh >= 0) break;
  }
  CHECK(fresh >= 0);
  CHECK(ioctl(old, DAVEOS_FBIOGET_INFO, &info) == -1 && errno == EIO);
  CHECK(read(old, &info, 1) == -1 && errno == EIO);
  CHECK(write(old, &info, 1) == -1 && errno == EIO);
  CHECK(lseek(old, 0, SEEK_SET) == -1);
  close(old);
  return fresh;
}

void exercise(int fd, uint32_t flags) {
  check_mode(fd, 640, 480, flags);
  DaveosFbMode mode{321, 240, 60000, DAVEOS_FB_XRGB8888, 0};
  CHECK(ioctl(fd, DAVEOS_FBIOSET_MODE, &mode) == 0);
  check_mode(fd, 321, 240, flags);
  mode.width = UINT32_MAX;
  CHECK(ioctl(fd, DAVEOS_FBIOSET_MODE, &mode) < 0);
  check_mode(fd, 321, 240, flags);
  constexpr int stride = 1344;
  DaveosFbFill fill{-1, 2, 3, 2, 0x123456};
  CHECK(ioctl(fd, DAVEOS_FBIOFILL, &fill) == 0);
  CHECK(pixel(fd, 2 * stride) == fill.color);
  CHECK(pixel(fd, 3 * stride + 4) == fill.color);
  CHECK(pixel(fd, 3 * stride + 8) == 0);

  uint32_t src[] = {1, 2, 3, 99, 4, 5, 6, 99};
  DaveosFbBlit b{reinterpret_cast<uintptr_t>(src), 16, -1, 1, 3, 2};
  CHECK(ioctl(fd, DAVEOS_FBIOBLIT, &b) == 0);
  CHECK(pixel(fd, stride) == 2 && pixel(fd, 2 * stride + 4) == 6);
  b.src_stride = 4;
  CHECK(ioctl(fd, DAVEOS_FBIOBLIT, &b) < 0);

  static uint8_t data[65536 + 17], got[sizeof(data)];
  for (size_t i = 0; i < sizeof(data); ++i) data[i] = static_cast<uint8_t>(i);
  CHECK(lseek(fd, 31, SEEK_SET) == 31);
  CHECK(write(fd, data, sizeof(data)) == sizeof(data));
  CHECK(lseek(fd, 0, SEEK_CUR) == 31 + sizeof(data));
  CHECK(lseek(fd, 31, SEEK_SET) == 31);
  CHECK(read(fd, got, sizeof(got)) == sizeof(got));
  CHECK(memcmp(data, got, sizeof(data)) == 0);
  CHECK(lseek(fd, -2, SEEK_END) == stride * 240 - 2);
  CHECK(write(fd, data, 4) == 2);
  CHECK(read(fd, got, 1) == 0 && write(fd, data, 1) == 0);
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 3);
  const bool hardware = strcmp(argv[1], "scanout") == 0;
  const uint32_t flags = hardware ? DAVEOS_FB_FLAG_SCANOUT | DAVEOS_FB_FLAG_RAMFB : 0;
  int fd = open("/dev/fb0", O_RDWR);
  CHECK(fd >= 0);
  check_mode(fd, 2560, 1920, flags);
  // davewm's first full-screen blit writes the background at the last pixel.
  // The initial surface there is zero. Don't race the compositor's first paint.
  const off_t last = 2560 * 1920 * 4 - 4;
  for (int i = 0; i < 200 && pixel(fd, last) == 0; ++i) usleep(10000);
  CHECK(pixel(fd, last) != 0);
  fd = restart(fd, atoi(argv[2]));
  exercise(fd, flags);
  close(fd);
  printf("ramfb_test: %s davewm, restart, modes and pixels ok\n", argv[1]);
  return 0;
}
