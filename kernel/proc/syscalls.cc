/*
 * Host-side I/O hooks for DaveCC's libc on bare metal.
 *
 * libcaarch64's printf/stdio call write(2). We redirect that to the UART so
 * hosted libc can be used without Linux syscalls. abort/_Exit halt the CPU.
 *
 * These keep C linkage because libc resolves them by their C names.
 */

#include "cpu.h"
#include "uart.h"

#include <contracts>
#include <stddef.h>
#include <unistd.h>

extern "C" ssize_t write(int fd, const void* buffer, size_t len) {
  (void)fd;
  uart.write(static_cast<const char*>(buffer), len);
  return static_cast<ssize_t>(len);
}

extern "C" __attribute__((noreturn)) void abort(void) {
  for (;;) {
    cpu_wait_for_event();
  }
}

extern "C" void _Exit(int status) {
  (void)status;
  abort();
}

extern "C" void _exit(int status) { _Exit(status); }

/*
 * Strong override of DaveCC libc's weak handler. Enforce then calls
 * __davecc_terminate → abort(), so we only need to report here.
 */
void handle_contract_violation(
    const std::contracts::contract_violation& violation) {
  uart.puts("contract violation: ");
  if (const char* c = violation.comment(); c != nullptr && c[0] != '\0') {
    uart.puts(c);
    uart.puts(" @ ");
  }
  auto loc = violation.location();
  if (const char* f = loc.file_name(); f != nullptr) {
    uart.puts(f);
  } else {
    uart.puts("?");
  }
  uart.puts("\n");
}
