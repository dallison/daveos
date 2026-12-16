#include "daveos_gpio.h"

#include "gpio_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct daveos_gpio {
  int fd;
  uint32_t lines;
  uint32_t flags;
};

daveos_gpio* daveos_gpio_open(const char* path) {
  const char* p = (path != NULL && path[0] != '\0') ? path : "/dev/gpiochip0";
  int fd = open(p, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return NULL;
  }
  struct DaveosGpioChipInfo info;
  memset(&info, 0, sizeof(info));
  if (ioctl(fd, DAVEOS_GPIO_GET_CHIPINFO, &info) != 0) {
    int err = errno;
    close(fd);
    errno = err;
    return NULL;
  }
  daveos_gpio* g = (daveos_gpio*)malloc(sizeof(*g));
  if (g == NULL) {
    close(fd);
    errno = ENOMEM;
    return NULL;
  }
  g->fd = fd;
  g->lines = info.lines;
  g->flags = info.flags;
  return g;
}

void daveos_gpio_close(daveos_gpio* g) {
  if (g == NULL) {
    return;
  }
  if (g->fd >= 0) {
    close(g->fd);
  }
  free(g);
}

int daveos_gpio_lines(const daveos_gpio* g) {
  if (g == NULL) {
    errno = EINVAL;
    return -1;
  }
  return (int)g->lines;
}

int daveos_gpio_is_hardware(const daveos_gpio* g) {
  if (g == NULL) {
    errno = EINVAL;
    return -1;
  }
  return (g->flags & DAVEOS_GPIO_CHIP_HARDWARE) != 0;
}

int daveos_gpio_set_input(daveos_gpio* g, unsigned line, int pull) {
  if (g == NULL || line >= g->lines || pull < 0 || pull > 2) {
    errno = EINVAL;
    return -1;
  }
  struct DaveosGpioConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.offset = line;
  cfg.flags = DAVEOS_GPIO_LINE_INPUT;
  if (pull == 1) {
    cfg.flags |= DAVEOS_GPIO_LINE_PULL_UP;
  } else if (pull == 2) {
    cfg.flags |= DAVEOS_GPIO_LINE_PULL_DOWN;
  } else {
    cfg.flags |= DAVEOS_GPIO_LINE_PULL_NONE;
  }
  if (ioctl(g->fd, DAVEOS_GPIO_SET_CONFIG, &cfg) != 0) {
    return -1;
  }
  return 0;
}

int daveos_gpio_set_output(daveos_gpio* g, unsigned line, int initial_high) {
  if (g == NULL || line >= g->lines) {
    errno = EINVAL;
    return -1;
  }
  struct DaveosGpioConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.offset = line;
  cfg.flags = DAVEOS_GPIO_LINE_OUTPUT;
  cfg.flags |= initial_high ? DAVEOS_GPIO_LINE_INIT_HIGH
                            : DAVEOS_GPIO_LINE_INIT_LOW;
  if (ioctl(g->fd, DAVEOS_GPIO_SET_CONFIG, &cfg) != 0) {
    return -1;
  }
  return 0;
}

int daveos_gpio_write(daveos_gpio* g, unsigned line, int value) {
  if (g == NULL || line >= g->lines) {
    errno = EINVAL;
    return -1;
  }
  struct DaveosGpioValues v;
  v.mask = 1ull << line;
  v.bits = value ? v.mask : 0;
  if (ioctl(g->fd, DAVEOS_GPIO_SET_VALUES, &v) != 0) {
    return -1;
  }
  return 0;
}

int daveos_gpio_read(daveos_gpio* g, unsigned line) {
  if (g == NULL || line >= g->lines) {
    errno = EINVAL;
    return -1;
  }
  struct DaveosGpioValues v;
  v.mask = 1ull << line;
  v.bits = 0;
  if (ioctl(g->fd, DAVEOS_GPIO_GET_VALUES, &v) != 0) {
    return -1;
  }
  return (v.bits & v.mask) != 0;
}
