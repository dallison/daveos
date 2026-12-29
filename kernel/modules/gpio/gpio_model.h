#pragma once

/*
 * GPIO request semantics and the software chip, shared by gpio.ko and the
 * userspace gpiod. Freestanding: neither side's error or copy helpers are
 * used here. A false return means the request was invalid.
 */

#include "gpio_abi.h"

#include <stdint.h>

/* In-memory lines, for machines without a GPIO controller. */
class SoftGpioLines {
 public:
  static constexpr uint32_t kLines = 54;

  [[nodiscard]] uint32_t lines() const { return kLines; }
  [[nodiscard]] const char* label() const { return "soft"; }
  [[nodiscard]] bool hardware() const { return false; }

  void set_direction(uint32_t line, bool output) {
    assign(&dir_out_, line, output);
  }
  /* |pull|: 0 none, 1 up, 2 down. */
  void set_pull(uint32_t line, int pull) { assign(&pull_up_, line, pull == 1); }
  [[nodiscard]] bool is_output(uint32_t line) const {
    return (dir_out_ >> line & 1u) != 0;
  }
  [[nodiscard]] bool read_line(uint32_t line) const {
    if ((level_ >> line & 1u) != 0) {
      return true;
    }
    /* Inputs follow the last written level, else the pull-up. */
    return !is_output(line) && (pull_up_ >> line & 1u) != 0;
  }
  void write_line(uint32_t line, bool high) { assign(&level_, line, high); }

 private:
  static void assign(uint64_t* word, uint32_t line, bool on) {
    const uint64_t bit = 1ull << line;
    *word = on ? *word | bit : *word & ~bit;
  }

  uint64_t level_ = 0;
  uint64_t dir_out_ = 0;
  uint64_t pull_up_ = 0;
};

template <class Lines>
bool gpio_set_config(Lines& chip, const DaveosGpioConfig& cfg) {
  if (cfg.offset >= chip.lines()) {
    return false;
  }
  const bool want_out = (cfg.flags & DAVEOS_GPIO_LINE_OUTPUT) != 0;
  const bool want_in = (cfg.flags & DAVEOS_GPIO_LINE_INPUT) != 0;
  if (want_out == want_in) {
    return false;
  }
  if (want_out) {
    const bool high = (cfg.flags & DAVEOS_GPIO_LINE_INIT_HIGH) != 0 &&
                      (cfg.flags & DAVEOS_GPIO_LINE_INIT_LOW) == 0;
    chip.set_direction(cfg.offset, true);
    chip.write_line(cfg.offset, high);
    return true;
  }
  int pull = 0;
  if ((cfg.flags & DAVEOS_GPIO_LINE_PULL_UP) != 0) {
    pull = 1;
  } else if ((cfg.flags & DAVEOS_GPIO_LINE_PULL_DOWN) != 0) {
    pull = 2;
  }
  chip.set_pull(cfg.offset, pull);
  chip.set_direction(cfg.offset, false);
  return true;
}

template <class Lines>
bool gpio_get_values(const Lines& chip, DaveosGpioValues* v) {
  if (v->mask == 0) {
    return false;
  }
  uint64_t out = 0;
  for (uint32_t i = 0; i < chip.lines() && i < 64; i++) {
    const uint64_t bit = 1ull << i;
    if ((v->mask & bit) != 0 && chip.read_line(i)) {
      out |= bit;
    }
  }
  v->bits = out;
  return true;
}

template <class Lines>
bool gpio_set_values(Lines& chip, const DaveosGpioValues& v) {
  if (v.mask == 0) {
    return false;
  }
  for (uint32_t i = 0; i < chip.lines() && i < 64; i++) {
    const uint64_t bit = 1ull << i;
    if ((v.mask & bit) == 0) {
      continue;
    }
    if (!chip.is_output(i)) {
      return false;
    }
    chip.write_line(i, (v.bits & bit) != 0);
  }
  return true;
}
