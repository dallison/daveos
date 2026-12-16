#include "gpio.h"

#include "daveos_gpio.h"
#include "gpio_abi.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/ioctl.h>
#include <unistd.h>

namespace daveos {

Gpio::~Gpio() { reset(); }

Gpio::Gpio(Gpio&& o) noexcept
    : fd_(o.fd_), lines_(o.lines_), flags_(o.flags_) {
  o.fd_ = -1;
}

Gpio& Gpio::operator=(Gpio&& o) noexcept {
  if (this != &o) {
    reset();
    fd_ = o.fd_;
    lines_ = o.lines_;
    flags_ = o.flags_;
    o.fd_ = -1;
  }
  return *this;
}

Gpio Gpio::open(const char* path) {
  const char* p =
      (path != nullptr && path[0] != '\0') ? path : "/dev/gpiochip0";
  int fd = ::open(p, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return {};
  }
  DaveosGpioChipInfo info{};
  if (ioctl(fd, DAVEOS_GPIO_GET_CHIPINFO, &info) != 0) {
    int err = errno;
    ::close(fd);
    errno = err;
    return {};
  }
  Gpio g;
  g.fd_ = fd;
  g.lines_ = info.lines;
  g.flags_ = info.flags;
  return g;
}

int Gpio::lines() const {
  if (fd_ < 0) {
    errno = EINVAL;
    return -1;
  }
  return static_cast<int>(lines_);
}

bool Gpio::hardware() const {
  return fd_ >= 0 && (flags_ & DAVEOS_GPIO_CHIP_HARDWARE) != 0;
}

int Gpio::set_input(unsigned line, GpioPull pull) {
  int p = static_cast<int>(pull);
  if (fd_ < 0 || line >= lines_ || p < 0 || p > 2) {
    errno = EINVAL;
    return -1;
  }
  DaveosGpioConfig cfg{};
  cfg.offset = line;
  cfg.flags = DAVEOS_GPIO_LINE_INPUT;
  if (p == 1) {
    cfg.flags |= DAVEOS_GPIO_LINE_PULL_UP;
  } else if (p == 2) {
    cfg.flags |= DAVEOS_GPIO_LINE_PULL_DOWN;
  } else {
    cfg.flags |= DAVEOS_GPIO_LINE_PULL_NONE;
  }
  if (ioctl(fd_, DAVEOS_GPIO_SET_CONFIG, &cfg) != 0) {
    return -1;
  }
  return 0;
}

int Gpio::set_output(unsigned line, bool initial_high) {
  if (fd_ < 0 || line >= lines_) {
    errno = EINVAL;
    return -1;
  }
  DaveosGpioConfig cfg{};
  cfg.offset = line;
  cfg.flags = DAVEOS_GPIO_LINE_OUTPUT;
  cfg.flags |= initial_high ? DAVEOS_GPIO_LINE_INIT_HIGH
                            : DAVEOS_GPIO_LINE_INIT_LOW;
  if (ioctl(fd_, DAVEOS_GPIO_SET_CONFIG, &cfg) != 0) {
    return -1;
  }
  return 0;
}

int Gpio::write(unsigned line, bool value) {
  if (fd_ < 0 || line >= lines_) {
    errno = EINVAL;
    return -1;
  }
  DaveosGpioValues v;
  v.mask = 1ull << line;
  v.bits = value ? v.mask : 0;
  if (ioctl(fd_, DAVEOS_GPIO_SET_VALUES, &v) != 0) {
    return -1;
  }
  return 0;
}

int Gpio::read(unsigned line) {
  if (fd_ < 0 || line >= lines_) {
    errno = EINVAL;
    return -1;
  }
  DaveosGpioValues v;
  v.mask = 1ull << line;
  v.bits = 0;
  if (ioctl(fd_, DAVEOS_GPIO_GET_VALUES, &v) != 0) {
    return -1;
  }
  return (v.bits & v.mask) != 0;
}

void Gpio::reset() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

}  // namespace daveos

struct daveos_gpio {
  daveos::Gpio dev;
};

extern "C" {

daveos_gpio* daveos_gpio_open(const char* path) {
  daveos::Gpio dev = daveos::Gpio::open(path);
  if (!dev) {
    return nullptr;
  }
  void* mem = std::malloc(sizeof(daveos_gpio));
  if (mem == nullptr) {
    errno = ENOMEM;
    return nullptr;
  }
  return new (mem) daveos_gpio{std::move(dev)};
}

void daveos_gpio_close(daveos_gpio* g) {
  if (g == nullptr) {
    return;
  }
  g->dev.~Gpio();
  std::free(g);
}

int daveos_gpio_lines(const daveos_gpio* g) {
  if (g == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return g->dev.lines();
}

int daveos_gpio_is_hardware(const daveos_gpio* g) {
  if (g == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return g->dev.hardware() ? 1 : 0;
}

int daveos_gpio_set_input(daveos_gpio* g, unsigned line, int pull) {
  if (g == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return g->dev.set_input(line, static_cast<daveos::GpioPull>(pull));
}

int daveos_gpio_set_output(daveos_gpio* g, unsigned line, int initial_high) {
  if (g == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return g->dev.set_output(line, initial_high != 0);
}

int daveos_gpio_write(daveos_gpio* g, unsigned line, int value) {
  if (g == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return g->dev.write(line, value != 0);
}

int daveos_gpio_read(daveos_gpio* g, unsigned line) {
  if (g == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return g->dev.read(line);
}

}  // extern "C"
