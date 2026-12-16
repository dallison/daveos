#pragma once

/*
 * SPI bus. Move-only; no exceptions. Methods return 0 or a byte count
 * on success, and -1 with errno set on failure. The C API in
 * daveos_spi.h is a wrapper around this class.
 */

#include <cstddef>

namespace daveos {

class Spi {
 public:
  /* |path| null or empty means "/dev/spidev0.0". */
  static Spi open(const char* path = nullptr);

  Spi() = default;
  ~Spi();

  Spi(const Spi&) = delete;
  Spi& operator=(const Spi&) = delete;
  Spi(Spi&& o) noexcept;
  Spi& operator=(Spi&& o) noexcept;

  [[nodiscard]] bool ok() const { return fd_ >= 0; }
  explicit operator bool() const { return ok(); }

  int set_mode(unsigned mode);
  int set_speed(unsigned hz);
  int transfer(const void* tx, void* rx, size_t len);
  [[nodiscard]] bool hardware() const;

  void reset();

 private:
  int fd_ = -1;
};

}  // namespace daveos
