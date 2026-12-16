#pragma once

/*
 * GPIO chip. Move-only; no exceptions. Methods return 0 on success and
 * -1 with errno set on failure. The C API in daveos_gpio.h is a wrapper
 * around this class.
 */

#include <cstdint>

namespace daveos {

enum class GpioPull : int { None = 0, Up = 1, Down = 2 };

class Gpio {
 public:
  /* |path| null or empty means "/dev/gpiochip0". */
  static Gpio open(const char* path = nullptr);

  Gpio() = default;
  ~Gpio();

  Gpio(const Gpio&) = delete;
  Gpio& operator=(const Gpio&) = delete;
  Gpio(Gpio&& o) noexcept;
  Gpio& operator=(Gpio&& o) noexcept;

  [[nodiscard]] bool ok() const { return fd_ >= 0; }
  explicit operator bool() const { return ok(); }

  [[nodiscard]] int lines() const;
  [[nodiscard]] bool hardware() const;

  int set_input(unsigned line, GpioPull pull = GpioPull::None);
  int set_output(unsigned line, bool initial_high = false);
  int write(unsigned line, bool value);
  int read(unsigned line);

  void reset();

 private:
  int fd_ = -1;
  uint32_t lines_ = 0;
  uint32_t flags_ = 0;
};

}  // namespace daveos
