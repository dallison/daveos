#include "boot_timer.h"

#include "boot_late.h"
#include "timer.h"

#include <stdio.h>
#include <string.h>

BootTimer boot_timer;

namespace {

constexpr std::string_view kLogin = "login: ";

}  // namespace

void BootTimer::start() {
  start_cnt_ = timer_get_count();
  started_ = true;
  login_printed_ = false;
  match_n_ = 0;
}

uint64_t BootTimer::cnt_to_ns(uint64_t cnt) const {
  uint64_t freq = timer_get_freq();
  if (freq == 0) {
    freq = 1;
  }
  const uint64_t sec = cnt / freq;
  const uint64_t rem = cnt % freq;
  return sec * 1000000000ull + (rem * 1000000000ull) / freq;
}

uint64_t BootTimer::elapsed_ns() const {
  if (!started_) {
    return 0;
  }
  const uint64_t now = timer_get_count();
  const uint64_t dt = now >= start_cnt_ ? now - start_cnt_ : 0;
  return cnt_to_ns(dt);
}

uint64_t BootTimer::elapsed_ms() const { return elapsed_ns() / 1000000ull; }

void BootTimer::mark(const char* what) const {
  if (!started_ || what == nullptr) {
    return;
  }
  printf("boot: %s %llu ms\n", what,
         static_cast<unsigned long long>(elapsed_ms()));
}

void BootTimer::print_login() {
  if (login_printed_) {
    return;
  }
  login_printed_ = true;
  printf("boot: %llu ms to login\n",
         static_cast<unsigned long long>(elapsed_ms()));
  if (defer_late_) {
    boot_late_devices();
  }
}

void BootTimer::note_console(std::string_view text) {
  if (!started_ || login_printed_ || text.empty()) {
    return;
  }
  for (char c : text) {
    if (match_n_ < kLogin.size()) {
      match_[match_n_++] = c;
    } else {
      memmove(match_, match_ + 1, kLogin.size() - 1);
      match_[kLogin.size() - 1] = c;
    }
    if (match_n_ == kLogin.size() &&
        std::string_view(match_, kLogin.size()) == kLogin) {
      print_login();
      return;
    }
  }
}

extern "C" uint64_t daveos_monotonic_ns(void) { return timer.monotonic_ns(); }

extern "C" uint64_t daveos_boot_elapsed_ns(void) {
  return boot_timer.elapsed_ns();
}
