/*
 * Exercise spi.ko through daveos::Spi. On QEMU the soft bus loops MOSI
 * back to MISO.
 */
#include "spi.h"

#include <davecc_daveos_syscalls.h>
#include <cstdarg>
#include <cstdint>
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
  (void)init_module("/lib/modules/spi.ko");
  daveos::Spi bus = daveos::Spi::open();
  if (!bus) {
    cons_printf("spi_demo: open failed\n");
    return 1;
  }
  if (bus.set_mode(0) != 0 || bus.set_speed(100000) != 0) {
    cons_printf("spi_demo: setup failed\n");
    return 2;
  }
  if (bus.hardware()) {
    cons_printf("spi_demo ok hw=1\n");
    bus.reset();
    (void)delete_module("spi");
    return 0;
  }
  const uint8_t tx[] = {0xa5, 0x5a, 0x01, 0xff};
  uint8_t rx[4] = {};
  if (bus.transfer(tx, rx, sizeof(tx)) != static_cast<int>(sizeof(tx)) ||
      rx[0] != tx[0] || rx[1] != tx[1] || rx[2] != tx[2] || rx[3] != tx[3]) {
    cons_printf("spi_demo: loopback %02x %02x %02x %02x\n", rx[0], rx[1],
                rx[2], rx[3]);
    return 3;
  }
  cons_printf("spi_demo ok\n");
  bus.reset();
  (void)delete_module("spi");
  return 0;
}
