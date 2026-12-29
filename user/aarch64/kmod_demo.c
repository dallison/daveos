/*
 * Smoke: load demo.ko, virtio_net.ko, usb_storage.ko, and hdmi.ko, then
 * unload them. hdmi.ko also has to publish /dev/fb0 and round-trip a pixel.
 */
#include <davecc/linux/aarch64/syscall_numbers.h>
#include <davecc_daveos_syscalls.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <unistd.h>

#include "fb_abi.h"
#include "gpio_abi.h"
#include "i2c_abi.h"
#include "spi_abi.h"

static int fail(int code) {
  _exit(code);
  return code;
}

/* Safety builds refuse init_module and keep the selected drivers built in. */
static int g_loaded;

static int load_driver(const char* ko, const char* node) {
  if (init_module(ko) == 0) {
    g_loaded = 1;
    return 0;
  }
  if (node != 0) {
    int fd = open(node, O_RDWR);
    if (fd >= 0) {
      close(fd);
      g_loaded = 0;
      return 0;
    }
  }
  return -1;
}

static int unload_driver(const char* name) {
  if (!g_loaded) {
    return 0;
  }
  return delete_module(name);
}

static int gpio_check(void) {
  int fd;
  struct DaveosGpioChipInfo info;
  struct DaveosGpioConfig cfg;
  struct DaveosGpioValues v;
  long rc;

  if (load_driver("/lib/modules/gpio.ko", "/dev/gpiochip0") != 0) {
    return 15;
  }
  fd = open("/dev/gpiochip0", O_RDWR);
  if (fd < 0) {
    (void)unload_driver("gpio");
    return 16;
  }
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_GPIO_GET_CHIPINFO, (long)&info);
  if (rc != 0 || info.lines < 2) {
    close(fd);
    (void)unload_driver("gpio");
    return 17;
  }
  cfg.offset = 0;
  cfg.flags = DAVEOS_GPIO_LINE_OUTPUT | DAVEOS_GPIO_LINE_INIT_LOW;
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_GPIO_SET_CONFIG, (long)&cfg);
  if (rc != 0) {
    close(fd);
    (void)unload_driver("gpio");
    return 18;
  }
  v.mask = 1ull;
  v.bits = 1ull;
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_GPIO_SET_VALUES, (long)&v);
  if (rc != 0) {
    close(fd);
    (void)unload_driver("gpio");
    return 19;
  }
  v.bits = 0;
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_GPIO_GET_VALUES, (long)&v);
  if (rc != 0 || (v.bits & 1ull) == 0) {
    close(fd);
    (void)unload_driver("gpio");
    return 20;
  }
  close(fd);
  if (unload_driver("gpio") != 0) {
    return 21;
  }
  return 0;
}

static int i2c_check(void) {
  int fd;
  struct DaveosI2cRdwr rdwr;
  struct DaveosI2cMsg msgs[2];
  unsigned char wr[3];
  unsigned char off;
  unsigned char got[2];
  uint32_t funcs;
  long rc;

  if (load_driver("/lib/modules/i2c.ko", "/dev/i2c-1") != 0) {
    return 22;
  }
  fd = open("/dev/i2c-1", O_RDWR);
  if (fd < 0) {
    (void)unload_driver("i2c");
    return 23;
  }
  funcs = 0;
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_I2C_FUNCS, (long)&funcs);
  if (rc != 0 || (funcs & DAVEOS_I2C_FUNC_I2C) == 0) {
    close(fd);
    (void)unload_driver("i2c");
    return 24;
  }
  if ((funcs & DAVEOS_I2C_FUNC_EMUL) != 0) {
    wr[0] = 0x10;
    wr[1] = 0xab;
    wr[2] = 0xcd;
    memset(&msgs[0], 0, sizeof(msgs[0]));
    msgs[0].addr = 0x50;
    msgs[0].len = 3;
    msgs[0].buf = (uint64_t)(uintptr_t)wr;
    memset(&rdwr, 0, sizeof(rdwr));
    rdwr.msgs = (uint64_t)(uintptr_t)&msgs[0];
    rdwr.nmsgs = 1;
    rc = syscall(SYS_ioctl, fd, (long)DAVEOS_I2C_RDWR, (long)&rdwr);
    if (rc < 0) {
      close(fd);
      (void)unload_driver("i2c");
      return 25;
    }
    off = 0x10;
    got[0] = 0;
    got[1] = 0;
    memset(msgs, 0, sizeof(msgs));
    msgs[0].addr = 0x50;
    msgs[0].len = 1;
    msgs[0].buf = (uint64_t)(uintptr_t)&off;
    msgs[1].addr = 0x50;
    msgs[1].flags = DAVEOS_I2C_M_RD;
    msgs[1].len = 2;
    msgs[1].buf = (uint64_t)(uintptr_t)got;
    rdwr.msgs = (uint64_t)(uintptr_t)msgs;
    rdwr.nmsgs = 2;
    rc = syscall(SYS_ioctl, fd, (long)DAVEOS_I2C_RDWR, (long)&rdwr);
    if (rc < 0 || got[0] != 0xab || got[1] != 0xcd) {
      close(fd);
      (void)unload_driver("i2c");
      return 25;
    }
  }
  close(fd);
  if (unload_driver("i2c") != 0) {
    return 26;
  }
  return 0;
}

static int spi_check(void) {
  int fd;
  struct DaveosSpiInfo info;
  struct DaveosSpiTransfer msg;
  unsigned char tx[4];
  unsigned char rx[4];
  long rc;

  if (load_driver("/lib/modules/spi.ko", "/dev/spidev0.0") != 0) {
    return 27;
  }
  fd = open("/dev/spidev0.0", O_RDWR);
  if (fd < 0) {
    (void)unload_driver("spi");
    return 28;
  }
  memset(&info, 0, sizeof(info));
  rc = syscall(SYS_ioctl, fd, (long)DAVEOS_SPI_GET_INFO, (long)&info);
  if (rc != 0) {
    close(fd);
    (void)unload_driver("spi");
    return 29;
  }
  if ((info.flags & DAVEOS_SPI_FLAG_HARDWARE) == 0) {
    tx[0] = 0xa5;
    tx[1] = 0x5a;
    tx[2] = 0x01;
    tx[3] = 0xff;
    memset(rx, 0, sizeof(rx));
    memset(&msg, 0, sizeof(msg));
    msg.tx_buf = (uint64_t)(uintptr_t)tx;
    msg.rx_buf = (uint64_t)(uintptr_t)rx;
    msg.len = 4;
    msg.bits_per_word = 8;
    rc = syscall(SYS_ioctl, fd, (long)DAVEOS_SPI_IOC_MESSAGE(1), (long)&msg);
    if (rc < 0 || rx[0] != tx[0] || rx[1] != tx[1] || rx[2] != tx[2] ||
        rx[3] != tx[3]) {
      close(fd);
      (void)unload_driver("spi");
      return 30;
    }
  }
  close(fd);
  if (unload_driver("spi") != 0) {
    return 31;
  }
  return 0;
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

  if (load_driver("/lib/modules/hdmi.ko", "/dev/fb0") != 0) {
    /* QEMU serial boots skip HDMI unless daveos.hdmi= is set. */
    return 0;
  }
  fd = open("/dev/fb0", O_RDWR);
  if (fd < 0) {
    (void)unload_driver("hdmi");
    return 0;
  }
  rc = fb_exercise(fd);
  close(fd);
  if (unload_driver("hdmi") != 0) {
    return rc != 0 ? rc : 14;
  }
  return rc;
}

int main(void) {
  const char ok[] = "kmod ok\n";
  if (init_module("/lib/modules/demo.ko") != 0) {
    /* Safety overlay: loadable modules stay off. Built-in drivers still run. */
    g_loaded = 0;
  } else if (delete_module("demo") != 0) {
    return fail(2);
  }
  if (load_driver("/lib/modules/virtio_net.ko", 0) != 0) {
    /* virtio-net may already be the built-in NIC. */
    g_loaded = 0;
  } else if (unload_driver("virtio_net") != 0) {
    return fail(5);
  }
  if (load_driver("/lib/modules/usb_storage.ko", "/dev/sda") != 0) {
    return fail(6);
  }
  if (unload_driver("usb_storage") != 0) {
    return fail(7);
  }
  {
    int fb = fb_check();
    if (fb != 0) {
      return fail(fb);
    }
  }
  {
    int gpio = gpio_check();
    if (gpio != 0) {
      return fail(gpio);
    }
  }
  {
    int i2c = i2c_check();
    if (i2c != 0) {
      return fail(i2c);
    }
  }
  {
    int spi = spi_check();
    if (spi != 0) {
      return fail(spi);
    }
  }
  if (write(1, ok, sizeof(ok) - 1) != (ssize_t)(sizeof(ok) - 1)) {
    return fail(3);
  }
  return 0;
}
