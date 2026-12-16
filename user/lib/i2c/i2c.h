#pragma once

/*
 * I2C bus. Move-only; no exceptions. Methods return 0 or a byte count
 * on success, and -1 with errno set on failure. The C API in
 * daveos_i2c.h is a wrapper around this class.
 */

#include <cstddef>

namespace daveos {

class I2c {
 public:
  /* |path| null or empty means "/dev/i2c-1". */
  static I2c open(const char* path = nullptr);

  I2c() = default;
  ~I2c();

  I2c(const I2c&) = delete;
  I2c& operator=(const I2c&) = delete;
  I2c(I2c&& o) noexcept;
  I2c& operator=(I2c&& o) noexcept;

  [[nodiscard]] bool ok() const { return fd_ >= 0; }
  explicit operator bool() const { return ok(); }

  int set_addr(unsigned addr);
  [[nodiscard]] bool hardware() const;
  int write(const void* buf, size_t len);
  int read(void* buf, size_t len);
  int write_read(const void* wbuf, size_t wlen, void* rbuf, size_t rlen);

  void reset();

 private:
  int fd_ = -1;
  unsigned addr_ = 0;
  bool have_addr_ = false;
};

}  // namespace daveos
