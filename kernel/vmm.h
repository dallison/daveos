#ifndef DAVEOS_VMM_H_
#define DAVEOS_VMM_H_

#include "kresult.h"

#include <cstddef>
#include <cstdint>

/*
 * User virtual layout (TTBR0, low 39-bit half):
 *   0x80000000  user ELF / stack (see USER_*).
 *
 * Kernel lives on TTBR1 (KERNEL_VA_BASE + PA). User L1 tables are empty
 * aside from explicit user mappings — no identity clone.
 *
 * Anonymous brk/mmap use the shared zero page with COW; fork shares frames
 * copy-on-write. Vmm::handle_fault resolves COW write faults.
 */

#define USER_CODE_BASE UINT64_C(0x80000000)
/* RX page with movz x16,#SIGRETURN; svc #0 — LR target after a caught signal. */
#define USER_SIGTRAMP_BASE UINT64_C(0x8000f000)
#define USER_STACK_BASE UINT64_C(0x80010000)
#define USER_STACK_PAGES 2u
#define USER_STACK_TOP (USER_STACK_BASE + USER_STACK_PAGES * 4096u)

/* brk heap grows up from here; mmap bump-allocates from USER_MMAP_BASE. */
#define USER_HEAP_BASE UINT64_C(0x80020000)
#define USER_HEAP_MAX UINT64_C(0x81000000)
#define USER_MMAP_BASE UINT64_C(0x81000000)
#define USER_MMAP_END UINT64_C(0x82000000)

#define USER_VA_MIN USER_CODE_BASE

#define VMM_PAGE_RX_EL0 1u
#define VMM_PAGE_RW_EL0 2u
#define VMM_PAGE_R_EL0 3u

enum class VmmFault : uint8_t {
  Handled = 0,
  Fatal = 1,
};

/* A user address space: a single TTBR0 L1 table and its mappings. */
class AddrSpace {
 public:
  uint64_t* l1 = nullptr;

  [[nodiscard]] KStatus create();

  /* Map one 4K page. |pa| is a physical address stored in the PTE. */
  [[nodiscard]] KStatus map_page(uintptr_t va, uintptr_t pa, unsigned flags)
      pre((va & 4095u) == 0)
      pre((pa & 4095u) == 0)
      pre(l1 != nullptr);

  [[nodiscard]] bool mapped(uintptr_t va) const pre(l1 != nullptr);

  /* Unmap and unref the frame at |va| (no-op if unmapped). */
  void unmap_page(uintptr_t va) pre((va & 4095u) == 0);

  /*
   * Demand-zero map [va, va+len): shared zero page, COW on write for RW.
   * |len| must be page-aligned. Fails if any page in the range is mapped.
   */
  [[nodiscard]] KStatus map_anon(uintptr_t va, size_t len, unsigned flags)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0)
      pre(len > 0);

  /* Unmap [va, va+len). |len| must be page-aligned. */
  void unmap_range(uintptr_t va, size_t len)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0);

  /* COW-share every user page from |src| into this (fresh) address space. */
  [[nodiscard]] KStatus clone_from(AddrSpace& src) pre(src.l1 != nullptr);

  /* Free all tables and unref mapped pages; leaves l1 == nullptr. */
  void destroy();

  /* Steal |other|'s tables (destroys any prior mapping in this). */
  void take_from(AddrSpace& other);

  /* No-op if l1 is null (kernel-only / destroyed spaces). */
  void activate() const;

  static void activate_kernel();

  static uint64_t* kernel_l1();

  /* Resolve a COW (or similar) fault; Fatal leaves the process to be killed. */
  [[nodiscard]] VmmFault handle_fault(uintptr_t far, uint64_t esr);

  /*
   * Ensure |va|'s page is privately writable (break COW if needed). Used by
   * UAccess::copyout so kernel writes do not see R/O COW PTEs as faults.
   */
  [[nodiscard]] KStatus make_writable(uintptr_t va)
      pre((va & 4095u) == 0)
      pre(l1 != nullptr);
};

static_assert(KernelObject<AddrSpace>);

namespace Vmm {
void init();
}

#endif /* DAVEOS_VMM_H_ */
