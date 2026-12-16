/*
 * Exercise gpio.ko through the C++ daveos::Gpio wrapper.
 * Loads the module if needed, toggles a soft line, then unloads.
 */
#include "gpio.h"

#include <davecc_daveos_syscalls.h>
#include <cstdarg>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

namespace {

void cons_printf(const char* fmt, ...) {
  char buf[128];
  va_list ap;
  va_start(ap, fmt);
  int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n <= 0) {
    return;
  }
  int fd = open("/dev/console", O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    fd = 1;
  }
  (void)write(fd, buf, static_cast<size_t>(n));
  if (fd != 1) {
    close(fd);
  }
}

}  // namespace

int main() {
  if (init_module("/lib/modules/gpio.ko") != 0) {
    /* Already loaded is fine. */
  }
  daveos::Gpio g = daveos::Gpio::open();
  if (!g) {
    cons_printf("gpio_demo: open failed\n");
    return 1;
  }
  if (g.lines() < 2) {
    cons_printf("gpio_demo: unexpected line count %d\n", g.lines());
    return 2;
  }
  if (g.set_output(0, false) != 0 || g.set_output(1, true) != 0) {
    cons_printf("gpio_demo: set_output failed\n");
    return 3;
  }
  if (g.write(0, true) != 0) {
    cons_printf("gpio_demo: write failed\n");
    return 4;
  }
  int a = g.read(0);
  int b = g.read(1);
  if (a != 1 || b != 1) {
    cons_printf("gpio_demo: read got %d %d\n", a, b);
    return 5;
  }
  if (g.write(0, false) != 0 || g.read(0) != 0) {
    cons_printf("gpio_demo: clear failed\n");
    return 6;
  }
  cons_printf("gpio_demo ok lines=%d hw=%d\n", g.lines(),
              g.hardware() ? 1 : 0);
  g.reset();
  (void)delete_module("gpio");
  return 0;
}
