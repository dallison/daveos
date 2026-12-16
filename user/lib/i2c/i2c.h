#pragma once

/*
 * C++ wrapper around the C daveos_i2c API. Move-only; no exceptions.
 * Methods return 0 or a byte count on success, and -1 with errno set
 * on failure.
 */

#include "daveos_i2c.h"

#include <cstddef>

namespace daveos {

class I2c {
 public:
  static I2c open(const char* path = nullptr) {
    return I2c(daveos_i2c_open(path));
  }

  I2c() = default;
  explicit I2c(daveos_i2c* bus) : bus_(bus) {}
  ~I2c() { reset(); }

  I2c(const I2c&) = delete;
  I2c& operator=(const I2c&) = delete;

  I2c(I2c&& o) noexcept : bus_(o.bus_) { o.bus_ = nullptr; }
  I2c& operator=(I2c&& o) noexcept {
    if (this != &o) {
      reset();
      bus_ = o.bus_;
      o.bus_ = nullptr;
    }
    return *this;
  }

  [[nodiscard]] bool ok() const { return bus_ != nullptr; }
  explicit operator bool() const { return ok(); }

  int set_addr(unsigned addr) { return daveos_i2c_set_addr(bus_, addr); }
  [[nodiscard]] bool hardware() const {
    return bus_ != nullptr && daveos_i2c_is_hardware(bus_) != 0;
  }
  int write(const void* buf, size_t len) {
    return daveos_i2c_write(bus_, buf, len);
  }
  int read(void* buf, size_t len) { return daveos_i2c_read(bus_, buf, len); }
  int write_read(const void* wbuf, size_t wlen, void* rbuf, size_t rlen) {
    return daveos_i2c_write_read(bus_, wbuf, wlen, rbuf, rlen);
  }

  void reset() {
    if (bus_ != nullptr) {
      daveos_i2c_close(bus_);
      bus_ = nullptr;
    }
  }

  [[nodiscard]] daveos_i2c* get() const { return bus_; }
  daveos_i2c* release() {
    daveos_i2c* p = bus_;
    bus_ = nullptr;
    return p;
  }

 private:
  daveos_i2c* bus_ = nullptr;
};

}  // namespace daveos
