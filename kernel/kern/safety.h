#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif

inline constexpr bool kSafetyBuild = DAVEOS_CONFIG_SAFETY != 0;

/* Page-aligned kernel image bounds from the linker script. */
extern "C" char _text_start[];
extern "C" char _text_end[];
extern "C" char _rodata_start[];
extern "C" char _rodata_end[];
extern "C" char _data_start[];
extern "C" char _end[];

/* True when this boot enabled the safety overlay. */
bool safety_enabled();

/* Split the kernel map, apply W^X, hide the zero page, set SCTLR bits. */
void safety_harden_map();

/* Alignment checks, SError path, watchdog. Called after PAN init. */
void safety_init_cpu();

/* Kick the watchdog after idle or a completed tick. */
void safety_watchdog_kick();

/* Paint a kernel stack and return the usable low address. */
void safety_paint_stack(void* base, size_t bytes);
size_t safety_stack_high_water(const void* base, size_t bytes);

/* Temporary kernel mapping of a hidden user frame. */
void* kmap_frame(void* frame);
void kunmap_frame(void* frame);

class FramePin {
 public:
  explicit FramePin(void* frame) : frame_(frame), va_(kmap_frame(frame)) {}
  ~FramePin() { kunmap_frame(frame_); }
  FramePin(const FramePin&) = delete;
  FramePin& operator=(const FramePin&) = delete;
  [[nodiscard]] void* get() const { return va_; }

 private:
  void* frame_;
  void* va_;
};

/* Syscall allowlist. Safety builds start default-deny except the boot
 * Unix set; ptrace, module load, and raw MMIO stay off that set. */
inline constexpr size_t kSyscallAllowWords = 80; /* 5120 bits */
struct SyscallAllow {
  uint64_t bits[kSyscallAllowWords]{};
  bool active = false;
};

void syscall_allow_unix(SyscallAllow* allow);
void syscall_allow_deny_all(SyscallAllow* allow);
[[nodiscard]] bool syscall_allowed(const SyscallAllow* allow, uint64_t nr);
void syscall_allow_set(SyscallAllow* allow, uint64_t nr, bool on);

/* Built-in copies of selected .ko drivers when the safety overlay is on. */
void safety_init_builtin_drivers();
/* USB storage enumerates after xHCI starts. Retry the builtin bind. */
void safety_usb_storage_attach();

/* QEMU SMMUv3 / Pi DMA policy. */
void safety_iommu_init();
[[nodiscard]] bool safety_dma_allowed();

/* EL2 monitor hooks used from boot assembly via C. */
void safety_el2_init();

void safety_watchdog_pet();

using SafetySErrorClaim = bool (*)(uint64_t esr, uint64_t far);
void safety_serror_claim(SafetySErrorClaim fn);

/* Only PCI requesters traverse the virt board's SMMU. An allocation by
 * itself never authorizes DMA. The owner keeps mapped pages pinned until
 * bus mastering has stopped and detach has completed successfully. */
namespace PciDma {
[[nodiscard]] bool attach(uint16_t requester);
[[nodiscard]] bool map(uint16_t requester, uintptr_t pa, size_t bytes);
[[nodiscard]] bool detach(uint16_t requester);
}  // namespace PciDma
void safety_smmu_poll();
