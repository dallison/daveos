/*
 * /dev/svcbench as a module: the baseline for the userspace transports. It
 * copies data to and from one buffer, as a driver with its own DMA memory
 * would. The character-device layer adds a copy through 1 KiB pieces.
 */
#include "daveos_syscalls.h"
#include "kmod_api.h"
#include "service_protocol.h"

#include <string.h>

namespace {

uint8_t g_data[4096];

long bench_read(void*, void* buf, unsigned long len, unsigned long long) {
  const unsigned long n = len < sizeof(g_data) ? len : sizeof(g_data);
  memcpy(buf, g_data, n);
  return static_cast<long>(n);
}

long bench_write(void*, const void* buf, unsigned long len,
                 unsigned long long) {
  const unsigned long n = len < sizeof(g_data) ? len : sizeof(g_data);
  memcpy(g_data, buf, n);
  return static_cast<long>(n);
}

}  // namespace

extern "C" {

const char daveos_mod_name[] = "svcbench";

int daveos_mod_init() {
  DaveosChrOps ops;
  memset(&ops, 0, sizeof(ops));
  ops.read = bench_read;
  ops.write = bench_write;
  if (daveos_chr_add(DAVEOS_SVCBENCH_RDEV, "svcbench", &ops) != 0) {
    return -1;
  }
  const int mk =
      daveos_mknod_chr(DAVEOS_SVCBENCH_PATH, DAVEOS_SVCBENCH_RDEV, 0600);
  if (mk != 0 && mk != -DAVEOS_EEXIST) {
    daveos_chr_remove(DAVEOS_SVCBENCH_RDEV);
    return -1;
  }
  return 0;
}

void daveos_mod_exit() { daveos_chr_remove(DAVEOS_SVCBENCH_RDEV); }

}  // extern "C"
