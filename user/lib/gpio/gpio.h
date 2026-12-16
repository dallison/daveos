#pragma once

/*
 * C++ wrapper around the C daveos_gpio API. Move-only; no exceptions.
 * Methods return 0 on success and -1 with errno set on failure.
 */

#include "daveos_gpio.h"

namespace daveos {

enum class GpioPull : int { None = 0, Up = 1, Down = 2 };

class Gpio {
 public:
  static Gpio open(const char* path = nullptr) {
    return Gpio(daveos_gpio_open(path));
  }

  Gpio() = default;
  explicit Gpio(daveos_gpio* g) : g_(g) {}
  ~Gpio() { reset(); }

  Gpio(const Gpio&) = delete;
  Gpio& operator=(const Gpio&) = delete;

  Gpio(Gpio&& o) noexcept : g_(o.g_) { o.g_ = nullptr; }
  Gpio& operator=(Gpio&& o) noexcept {
    if (this != &o) {
      reset();
      g_ = o.g_;
      o.g_ = nullptr;
    }
    return *this;
  }

  [[nodiscard]] bool ok() const { return g_ != nullptr; }
  explicit operator bool() const { return ok(); }

  [[nodiscard]] int lines() const {
    return g_ != nullptr ? daveos_gpio_lines(g_) : -1;
  }
  [[nodiscard]] bool hardware() const {
    return g_ != nullptr && daveos_gpio_is_hardware(g_) != 0;
  }

  int set_input(unsigned line, GpioPull pull = GpioPull::None) {
    return daveos_gpio_set_input(g_, line, static_cast<int>(pull));
  }
  int set_output(unsigned line, bool initial_high = false) {
    return daveos_gpio_set_output(g_, line, initial_high ? 1 : 0);
  }
  int write(unsigned line, bool value) {
    return daveos_gpio_write(g_, line, value ? 1 : 0);
  }
  int read(unsigned line) { return daveos_gpio_read(g_, line); }

  void reset() {
    if (g_ != nullptr) {
      daveos_gpio_close(g_);
      g_ = nullptr;
    }
  }

  [[nodiscard]] daveos_gpio* get() const { return g_; }
  daveos_gpio* release() {
    daveos_gpio* p = g_;
    g_ = nullptr;
    return p;
  }

 private:
  daveos_gpio* g_ = nullptr;
};

}  // namespace daveos
