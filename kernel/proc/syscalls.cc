/*
 * Host-side I/O hooks for DaveCC's libc on bare metal.
 *
 * libcaarch64's printf/stdio call write(2). We redirect that to the UART so
 * hosted libc can be used without Linux syscalls. abort/_Exit halt the CPU.
 *
 * These keep C linkage because libc resolves them by their C names.
 */

#include "cpu.h"
#include "klog.h"
#include "tombstone.h"
#include "uart.h"

#include <contracts>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

namespace {

constexpr size_t kCaptureCap = 8192;
char g_capture[kCaptureCap];
size_t g_capture_len = 0;
bool g_capturing = false;

}  // namespace

void kernel_log_capture_begin() {
  if (g_capturing) {
    return;
  }
  g_capture_len = 0;
  g_capturing = true;
}

void kernel_log_capture_end(const char** data, size_t* len) {
  g_capturing = false;
  if (g_capture_len < kCaptureCap) {
    g_capture[g_capture_len] = '\0';
  }
  if (data != nullptr) {
    *data = g_capture;
  }
  if (len != nullptr) {
    *len = g_capture_len;
  }
}

extern "C" ssize_t write(int fd, const void* buffer, size_t len) {
  (void)fd;
  if (g_capturing && buffer != nullptr && len > 0 &&
      g_capture_len < kCaptureCap) {
    size_t n = len;
    if (n > kCaptureCap - g_capture_len) {
      n = kCaptureCap - g_capture_len;
    }
    memcpy(g_capture + g_capture_len, buffer, n);
    g_capture_len += n;
  }
  uart.write(static_cast<const char*>(buffer), len);
  return static_cast<ssize_t>(len);
}

extern "C" __attribute__((noreturn)) void abort(void) {
  tombstone_kernel_panic("kernel abort");
  uart.puts("halting\n");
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
  tombstone_kernel_panic("contract violation");
}
