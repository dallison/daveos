// AArch64 CRC-32 (IEEE, reflected) using the CRC32B/W/X instructions. Built
// into the kernel and into the userspace subspace client, which links the
// portable kernel/subspace/crc32.cc. Declared in kernel/sched/cpu.h.

#include "cpu.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {

bool cpu_has_crc32(void) { return true; }

uint32_t cpu_crc32_update(uint32_t crc, const uint8_t* data, size_t length) {
  if (data == nullptr && length != 0) {
    return crc;
  }
  size_t i = 0;
  /* Align to 8 for crc32x when possible. */
  while (i < length && ((reinterpret_cast<uintptr_t>(data + i) & 7u) != 0)) {
    uint32_t b = data[i];
    __asm__ volatile("crc32b %w0, %w0, %w1" : "+r"(crc) : "r"(b));
    i++;
  }
  for (; i + 8 <= length; i += 8) {
    uint64_t v = 0;
    memcpy(&v, data + i, sizeof(v));
    __asm__ volatile("crc32x %w0, %w0, %x1" : "+r"(crc) : "r"(v));
  }
  if (i + 4 <= length) {
    uint32_t v = 0;
    memcpy(&v, data + i, sizeof(v));
    __asm__ volatile("crc32w %w0, %w0, %w1" : "+r"(crc) : "r"(v));
    i += 4;
  }
  for (; i < length; i++) {
    uint32_t b = data[i];
    __asm__ volatile("crc32b %w0, %w0, %w1" : "+r"(crc) : "r"(b));
  }
  return crc;
}

}  // extern "C"
