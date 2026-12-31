#include "videocore.h"

#include "board.h"

#ifdef DAVEOS_BOARD_RPI4
#include "cpu.h"
#include "irqsave.h"
#include "timer.h"

#include <cstring>

bool VideoCoreMailbox::call(std::span<uint32_t> message) {
  // Wi-Fi power, HDMI, audio and the existing VL805 exchange share a FIFO.
  // All hold the kernel lock and mask preemption from write through reply.
  IrqSave irq;
  if (stalled_ || message.size() < 6 || message.size_bytes() > sizeof(dma_) ||
      message[0] != message.size_bytes() || message[1] || message.back()) return false;

  const auto va = reinterpret_cast<uintptr_t>(dma_);
  const auto pa = virt_to_phys(va);
  if ((pa & 63u) || pa > 0x40000000u - sizeof(dma_)) return false;
  const auto word = static_cast<uint32_t>(pa) | 0xc0000000u | 8u;
  auto* regs = reinterpret_cast<volatile uint32_t*>(phys_to_virt(0xfe00b880u));
  std::memcpy(dma_, message.data(), message.size_bytes());
  cpu_dcache_clean_range(va, sizeof(dma_));
  cpu_dma_barrier();
  const uint64_t end = timer.monotonic_ns() + 200000000ull;
  while (regs[0x38 / 4] & 0x80000000u) {
    if (timer.monotonic_ns() >= end) return false;
  }
  regs[0x20 / 4] = word;
  cpu_dma_barrier();
  while (timer.monotonic_ns() < end) {
    if ((regs[0x18 / 4] & 0x40000000u) || regs[0] != word) continue;
    cpu_dma_barrier();
    cpu_dcache_invalidate_range(va, sizeof(dma_));
    cpu_dma_barrier();
    if (dma_[0] != message.size_bytes() || dma_[1] != 0x80000000u ||
        dma_[message.size() - 1] != 0) return false;
    std::memcpy(message.data(), dma_, message.size_bytes());
    return true;
  }
  // Only this client is retired. Other clients use distinct bus addresses.
  stalled_ = true;
  return false;
}
#endif
