#include "spi.h"

#include "daveos_spi.h"
#include "spi_abi.h"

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

Spi::~Spi() { reset(); }

Spi::Spi(Spi&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }

Spi& Spi::operator=(Spi&& o) noexcept {
  if (this != &o) {
    reset();
    fd_ = o.fd_;
    o.fd_ = -1;
  }
  return *this;
}

Spi Spi::open(const char* path) {
  const char* p =
      (path != nullptr && path[0] != '\0') ? path : "/dev/spidev0.0";
  int fd = ::open(p, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return {};
  }
  Spi bus;
  bus.fd_ = fd;
  return bus;
}

int Spi::set_mode(unsigned mode) {
  if (fd_ < 0) {
    errno = EINVAL;
    return -1;
  }
  uint8_t m = static_cast<uint8_t>(mode);
  if (ioctl(fd_, DAVEOS_SPI_IOC_WR_MODE, &m) != 0) {
    return -1;
  }
  return 0;
}

int Spi::set_speed(unsigned hz) {
  if (fd_ < 0 || hz == 0) {
    errno = EINVAL;
    return -1;
  }
  uint32_t speed = hz;
  if (ioctl(fd_, DAVEOS_SPI_IOC_WR_SPEED, &speed) != 0) {
    return -1;
  }
  return 0;
}

int Spi::transfer(const void* tx, void* rx, size_t len) {
  if (fd_ < 0 || len == 0 || len > DAVEOS_SPI_MAX_LEN) {
    errno = EINVAL;
    return -1;
  }
  DaveosSpiTransfer msg{};
  msg.tx_buf = reinterpret_cast<uint64_t>(tx);
  msg.rx_buf = reinterpret_cast<uint64_t>(rx);
  msg.len = static_cast<uint32_t>(len);
  msg.bits_per_word = 8;
  if (ioctl(fd_, DAVEOS_SPI_IOC_MESSAGE(1), &msg) < 0) {
    return -1;
  }
  return static_cast<int>(len);
}

bool Spi::hardware() const {
  if (fd_ < 0) {
    errno = EINVAL;
    return false;
  }
  DaveosSpiInfo info{};
  if (ioctl(fd_, DAVEOS_SPI_GET_INFO, &info) != 0) {
    return false;
  }
  errno = 0;
  return (info.flags & DAVEOS_SPI_FLAG_HARDWARE) != 0;
}

void Spi::reset() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

}  // namespace daveos

struct daveos_spi {
  daveos::Spi dev;
};

extern "C" {

daveos_spi* daveos_spi_open(const char* path) {
  daveos::Spi dev = daveos::Spi::open(path);
  if (!dev) {
    return nullptr;
  }
  void* mem = std::malloc(sizeof(daveos_spi));
  if (mem == nullptr) {
    errno = ENOMEM;
    return nullptr;
  }
  return new (mem) daveos_spi{std::move(dev)};
}

void daveos_spi_close(daveos_spi* bus) {
  if (bus == nullptr) {
    return;
  }
  bus->dev.~Spi();
  std::free(bus);
}

int daveos_spi_set_mode(daveos_spi* bus, unsigned mode) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return bus->dev.set_mode(mode);
}

int daveos_spi_set_speed(daveos_spi* bus, unsigned hz) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return bus->dev.set_speed(hz);
}

int daveos_spi_transfer(daveos_spi* bus, const void* tx, void* rx, size_t len) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return bus->dev.transfer(tx, rx, len);
}

int daveos_spi_is_hardware(const daveos_spi* bus) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  errno = 0;
  bool hw = bus->dev.hardware();
  if (errno != 0) {
    return -1;
  }
  return hw ? 1 : 0;
}

}  // extern "C"
