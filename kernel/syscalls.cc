/*
 * Host-side I/O hooks for DaveCC's libc on bare metal.
 *
 * libcaarch64's printf/stdio call write(2). We redirect that to the UART so
 * hosted libc can be used without Linux syscalls. abort/_Exit halt the CPU.
 *
 * These keep C linkage because libc resolves them by their C names.
 */

#include "uart.h"

#include <stddef.h>
#include <unistd.h>

extern "C" ssize_t write(int fd, const void* buffer, size_t len) {
  (void)fd;
  Uart::write(static_cast<const char*>(buffer), len);
  return static_cast<ssize_t>(len);
}

extern "C" __attribute__((noreturn)) void abort(void) {
  for (;;) {
    __asm__ volatile("wfe");
  }
}

extern "C" void _Exit(int status) {
  (void)status;
  abort();
}

extern "C" void _exit(int status) { _Exit(status); }
