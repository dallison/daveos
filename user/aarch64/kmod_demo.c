/*
 * Smoke: load demo.ko, virtio_net.ko, usb_storage.ko, and hdmi.ko, then
 * unload them. hdmi.ko also has to publish /dev/fb0 and round-trip a pixel.
 */
#include <davecc/linux/aarch64/syscall_numbers.h>
#include <davecc_daveos_syscalls.h>
#include <fcntl.h>
#include <stdint.h>
#include <syscall.h>
#include <unistd.h>

#include "fb_abi.h"

static int fail(int code) {
  _exit(code);
  return code;
}

static int fb_exercise(int fd) {
  struct DaveosFbInfo info;
  struct DaveosFbFill fill;
  struct DaveosFbMode mode;
  uint32_t pixel;
  long rc;

  if (fd < 0) {
    return 9;
  }
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_FBIOGET_INFO, (long)&info);
  /* Without -device ramfb the surface is memory. With it, the window is the
   * scanout and says so with RAMFB. Any other scanout is wrong here. */
  if (rc != 0 || info.width != 640 || info.height != 480 ||
      info.stride != 2560 || info.format != DAVEOS_FB_XRGB8888 ||
      info.bpp != 32 ||
      ((info.flags & DAVEOS_FB_FLAG_SCANOUT) != 0 &&
       (info.flags & DAVEOS_FB_FLAG_RAMFB) == 0)) {
    return 10;
  }
  fill.x = 0;
  fill.y = 0;
  fill.width = 1;
  fill.height = 1;
  fill.color = 0x00ff0000u;
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_FBIOFILL, (long)&fill);
  if (rc != 0 || lseek(fd, 0, SEEK_SET) != 0) {
    return 11;
  }
  pixel = 0;
  if (read(fd, &pixel, 4) != 4 || pixel != 0x00ff0000u) {
    return 11;
  }
  pixel = 0x0000ff00u;
  if (lseek(fd, 8, SEEK_SET) != 8 || write(fd, &pixel, 4) != 4) {
    return 11;
  }
  pixel = 0;
  if (lseek(fd, 8, SEEK_SET) != 8 || read(fd, &pixel, 4) != 4 ||
      pixel != 0x0000ff00u) {
    return 11;
  }
  mode.width = 320;
  mode.height = 240;
  mode.refresh_millihz = 60000;
  mode.format = DAVEOS_FB_XRGB8888;
  mode.port = 0;
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_FBIOSET_MODE, (long)&mode);
  if (rc != 0) {
    return 12;
  }
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_FBIOGET_INFO, (long)&info);
  if (rc != 0 || info.width != 320 || info.height != 240 || info.stride != 1280) {
    return 12;
  }
  mode.width = 8000;
  mode.height = 8000;
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_FBIOSET_MODE, (long)&mode);
  if (rc == 0) {
    return 13;
  }
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_FBIOGET_INFO, (long)&info);
  if (rc != 0 || info.width != 320 || info.height != 240) {
    return 13;
  }
  return 0;
}

static int fb_check(void) {
  int fd;
  int rc;

  if (init_module("/lib/modules/hdmi.ko") != 0) {
    return 8;
  }
  fd = open("/dev/fb0", O_RDWR);
  rc = fb_exercise(fd);
  if (fd >= 0) {
    close(fd);
  }
  if (delete_module("hdmi") != 0) {
    return rc != 0 ? rc : 14;
  }
  return rc;
}

int main(void) {
  const char ok[] = "kmod ok\n";
  if (init_module("/lib/modules/demo.ko") != 0) {
    return fail(1);
  }
  if (delete_module("demo") != 0) {
    return fail(2);
  }
  if (init_module("/lib/modules/virtio_net.ko") != 0) {
    return fail(4);
  }
  if (delete_module("virtio_net") != 0) {
    return fail(5);
  }
  if (init_module("/lib/modules/usb_storage.ko") != 0) {
    return fail(6);
  }
  if (delete_module("usb_storage") != 0) {
    return fail(7);
  }
  {
    int fb = fb_check();
    if (fb != 0) {
      return fail(fb);
    }
  }
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(3);
  }
  return 0;
}
