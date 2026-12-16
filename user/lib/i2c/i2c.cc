#include "i2c.h"

#include "daveos_i2c.h"
#include "i2c_abi.h"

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
namespace {

int rdwr(int fd, DaveosI2cMsg* msgs, unsigned nmsgs) {
  DaveosI2cRdwr req{};
  req.msgs = reinterpret_cast<uint64_t>(msgs);
  req.nmsgs = nmsgs;
  if (ioctl(fd, DAVEOS_I2C_RDWR, &req) < 0) {
    return -1;
  }
  return 0;
}

}  // namespace

I2c::~I2c() { reset(); }

I2c::I2c(I2c&& o) noexcept
    : fd_(o.fd_), addr_(o.addr_), have_addr_(o.have_addr_) {
  o.fd_ = -1;
  o.have_addr_ = false;
}

I2c& I2c::operator=(I2c&& o) noexcept {
  if (this != &o) {
    reset();
    fd_ = o.fd_;
    addr_ = o.addr_;
    have_addr_ = o.have_addr_;
    o.fd_ = -1;
    o.have_addr_ = false;
  }
  return *this;
}

I2c I2c::open(const char* path) {
  const char* p = (path != nullptr && path[0] != '\0') ? path : "/dev/i2c-1";
  int fd = ::open(p, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return {};
  }
  I2c bus;
  bus.fd_ = fd;
  return bus;
}

int I2c::set_addr(unsigned addr) {
  if (fd_ < 0 || addr > 0x7f) {
    errno = EINVAL;
    return -1;
  }
  if (ioctl(fd_, DAVEOS_I2C_SLAVE, static_cast<unsigned long>(addr)) != 0) {
    return -1;
  }
  addr_ = addr;
  have_addr_ = true;
  return 0;
}

bool I2c::hardware() const {
  if (fd_ < 0) {
    errno = EINVAL;
    return false;
  }
  uint32_t funcs = 0;
  if (ioctl(fd_, DAVEOS_I2C_FUNCS, &funcs) != 0) {
    return false;
  }
  errno = 0;
  return (funcs & DAVEOS_I2C_FUNC_EMUL) == 0;
}

int I2c::write(const void* buf, size_t len) {
  if (fd_ < 0 || !have_addr_ || buf == nullptr || len == 0 ||
      len > DAVEOS_I2C_MAX_LEN) {
    errno = EINVAL;
    return -1;
  }
  DaveosI2cMsg msg{};
  msg.addr = static_cast<uint16_t>(addr_);
  msg.len = static_cast<uint16_t>(len);
  msg.buf = reinterpret_cast<uint64_t>(buf);
  if (rdwr(fd_, &msg, 1) != 0) {
    return -1;
  }
  return static_cast<int>(len);
}

int I2c::read(void* buf, size_t len) {
  if (fd_ < 0 || !have_addr_ || buf == nullptr || len == 0 ||
      len > DAVEOS_I2C_MAX_LEN) {
    errno = EINVAL;
    return -1;
  }
  DaveosI2cMsg msg{};
  msg.addr = static_cast<uint16_t>(addr_);
  msg.flags = DAVEOS_I2C_M_RD;
  msg.len = static_cast<uint16_t>(len);
  msg.buf = reinterpret_cast<uint64_t>(buf);
  if (rdwr(fd_, &msg, 1) != 0) {
    return -1;
  }
  return static_cast<int>(len);
}

int I2c::write_read(const void* wbuf, size_t wlen, void* rbuf, size_t rlen) {
  if (fd_ < 0 || !have_addr_ || wbuf == nullptr || rbuf == nullptr ||
      wlen == 0 || rlen == 0 || wlen > DAVEOS_I2C_MAX_LEN ||
      rlen > DAVEOS_I2C_MAX_LEN) {
    errno = EINVAL;
    return -1;
  }
  DaveosI2cMsg msgs[2]{};
  msgs[0].addr = static_cast<uint16_t>(addr_);
  msgs[0].len = static_cast<uint16_t>(wlen);
  msgs[0].buf = reinterpret_cast<uint64_t>(wbuf);
  msgs[1].addr = static_cast<uint16_t>(addr_);
  msgs[1].flags = DAVEOS_I2C_M_RD;
  msgs[1].len = static_cast<uint16_t>(rlen);
  msgs[1].buf = reinterpret_cast<uint64_t>(rbuf);
  if (rdwr(fd_, msgs, 2) != 0) {
    return -1;
  }
  return static_cast<int>(rlen);
}

void I2c::reset() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  have_addr_ = false;
}

}  // namespace daveos

struct daveos_i2c {
  daveos::I2c dev;
};

extern "C" {

daveos_i2c* daveos_i2c_open(const char* path) {
  daveos::I2c dev = daveos::I2c::open(path);
  if (!dev) {
    return nullptr;
  }
  void* mem = std::malloc(sizeof(daveos_i2c));
  if (mem == nullptr) {
    errno = ENOMEM;
    return nullptr;
  }
  return new (mem) daveos_i2c{std::move(dev)};
}

void daveos_i2c_close(daveos_i2c* bus) {
  if (bus == nullptr) {
    return;
  }
  bus->dev.~I2c();
  std::free(bus);
}

int daveos_i2c_set_addr(daveos_i2c* bus, unsigned addr) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return bus->dev.set_addr(addr);
}

int daveos_i2c_is_hardware(const daveos_i2c* bus) {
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

int daveos_i2c_write(daveos_i2c* bus, const void* buf, size_t len) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return bus->dev.write(buf, len);
}

int daveos_i2c_read(daveos_i2c* bus, void* buf, size_t len) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return bus->dev.read(buf, len);
}

int daveos_i2c_write_read(daveos_i2c* bus, const void* wbuf, size_t wlen,
                          void* rbuf, size_t rlen) {
  if (bus == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return bus->dev.write_read(wbuf, wlen, rbuf, rlen);
}

}  // extern "C"
