/*
 * Exercise i2c.ko through daveos::I2c. On QEMU the soft bus is a 256-byte
 * EEPROM at address 0x50.
 */
#include "i2c.h"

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
  (void)init_module("/lib/modules/i2c.ko");
  daveos::I2c bus = daveos::I2c::open();
  if (!bus) {
    cons_printf("i2c_demo: open failed\n");
    return 1;
  }
  if (bus.set_addr(0x50) != 0) {
    cons_printf("i2c_demo: set_addr failed\n");
    return 2;
  }
  if (bus.hardware()) {
    cons_printf("i2c_demo ok hw=1\n");
    bus.reset();
    (void)delete_module("i2c");
    return 0;
  }
  const uint8_t wr[] = {0x10, 0xab, 0xcd};
  if (bus.write(wr, sizeof(wr)) != static_cast<int>(sizeof(wr))) {
    cons_printf("i2c_demo: write failed\n");
    return 3;
  }
  const uint8_t off[] = {0x10};
  uint8_t got[2] = {};
  if (bus.write_read(off, sizeof(off), got, sizeof(got)) != 2 ||
      got[0] != 0xab || got[1] != 0xcd) {
    cons_printf("i2c_demo: read got %02x %02x\n", got[0], got[1]);
    return 4;
  }
  if (bus.set_addr(0x51) == 0 && bus.write(off, sizeof(off)) == 1) {
    cons_printf("i2c_demo: missing slave was accepted\n");
    return 5;
  }
  cons_printf("i2c_demo ok\n");
  bus.reset();
  (void)delete_module("i2c");
  return 0;
}
