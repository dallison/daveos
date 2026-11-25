/*
 * Host-side I/O hooks for DaveCC's libc on bare metal.
 *
 * libcaarch64's printf/stdio call write(2). We redirect that to the UART so
 * hosted libc can be used without Linux syscalls. abort/_Exit halt the CPU.
 */

#include "uart.h"

#include <stddef.h>
#include <unistd.h>

ssize_t write(int fd, const void *buffer, size_t len) {
  (void)fd;
  uart_write((const char *)buffer, len);
  return (ssize_t)len;
}

__attribute__((noreturn)) void abort(void) {
  for (;;) {
    __asm__ volatile("wfe");
  }
}

void _Exit(int status) {
  (void)status;
  abort();
}

void _exit(int status) { _Exit(status); }
