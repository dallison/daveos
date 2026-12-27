#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string_view>

/*
 * Boot stopwatch. start() records CNTPCT at kernel entry. The first
 * console write that contains "login: " prints milliseconds since that
 * stamp. HDMI and other late bring-up use elapsed_ms() the same way.
 */
class BootTimer {
 public:
  void start();
  [[nodiscard]] uint64_t elapsed_ns() const;
  [[nodiscard]] uint64_t elapsed_ms() const;
  /* Print milliseconds since kernel entry. */
  void mark(const char* what) const;
  /* Watch userspace console output for the login prompt. */
  void note_console(std::string_view text);
  /* Shell boots leave USB and Wi-Fi until the login prompt. */
  void defer_late_devices() { defer_late_ = true; }

 private:
  [[nodiscard]] uint64_t cnt_to_ns(uint64_t cnt) const;
  void print_login();

  uint64_t start_cnt_ = 0;
  bool started_ = false;
  bool login_printed_ = false;
  bool defer_late_ = false;
  char match_[7]{};
  size_t match_n_ = 0;
};

extern BootTimer boot_timer;

extern "C" {
uint64_t daveos_monotonic_ns(void);
uint64_t daveos_boot_elapsed_ns(void);
}
