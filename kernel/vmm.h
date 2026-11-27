#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>

/*
 * User virtual layout (TTBR0, 39-bit half, T0SZ=25):
 *
 *   0x0000000080000000  ELF / sigtramp / brk / DSO / mmap
 *   0x00000000ff800000  stack limit (grows down toward here)
 *   0x0000000100000000  stack top (exclusive; initial SP)
 *
 * Kernel lives on TTBR1 (KERNEL_VA_BASE + PA). User L1 tables are empty
 * aside from explicit user mappings — no identity clone.
 *
 * Anonymous brk/mmap/stack use the shared zero page with COW; fork shares
 * frames copy-on-write. Vmm::handle_fault resolves COW and stack growth.
 */

#define USER_CODE_BASE UINT64_C(0x80000000)
/*
 * Fixed pages sit at 0x82000000 so ELF text/data may use the first 32 MiB
 * (needed for self-hosted davecc and other large /bin tools).
 * Legacy name: signal LR targets __kernel_rt_sigreturn inside the vDSO.
 */
#define USER_SIGTRAMP_BASE UINT64_C(0x82000000)
/* RX page: worker thread trampoline (tls_init → fn → tls_fini → THREAD_EXIT). */
#define USER_THREAD_TRAMP_BASE UINT64_C(0x82001000)
/* See kernel/vdso.h: USER_VVAR_BASE 0x82003000, USER_VDSO_BASE 0x82004000. */

/*
 * brk heap grows up from here toward USER_DSO_BASE. Anon mmap bump-allocates
 * above the DSO window so malloc/sbrk can use a large contiguous range.
 * Main thread stack is already high (USER_STACK_TOP); no move needed.
 */
#define USER_HEAP_BASE UINT64_C(0x82010000)
#define USER_HEAP_MAX UINT64_C(0x90000000)
/* Late-loaded DSOs (dlopen) / ET_EXEC interpreter at USER_DSO_BASE. */
#define USER_DSO_BASE UINT64_C(0x90000000)
#define USER_DSO_END UINT64_C(0xa0000000)
#define USER_MMAP_BASE UINT64_C(0xa0000000)
/* Per-thread stacks (256 KiB) and anon maps share this window. */
#define USER_MMAP_END UINT64_C(0xc0000000)
/* Default user stack for THREAD_CREATE workers (growable main stack is separate). */
#define USER_THREAD_STACK_SIZE (UINT64_C(256) * 1024u)
#define AARCH64_TLS_TCB_SIZE 16u

/*
 * High growable user stack: SP starts at USER_STACK_TOP and faults map pages
 * down to USER_STACK_LIMIT (guard — access at/below limit is fatal).
 */
#define USER_STACK_TOP UINT64_C(0x100000000)
#define USER_STACK_MAX (UINT64_C(8) * 1024u * 1024u) /* 8 MiB */
#define USER_STACK_LIMIT (USER_STACK_TOP - USER_STACK_MAX)
#define USER_STACK_INIT_PAGES 1u

#define USER_VA_MIN USER_CODE_BASE
#define USER_VA_MAX USER_STACK_TOP

#define VMM_PAGE_RX_EL0 1u
#define VMM_PAGE_RW_EL0 2u
#define VMM_PAGE_R_EL0 3u
/* Soft PTE marker for MAP_SHARED pages (must match vmm.cc PTE_SOFT_SHARED). */
inline constexpr uint64_t VMM_SOFT_SHARED = UINT64_C(1) << 57;

enum class VmmFault : uint8_t {
  Handled = 0,
  Fatal = 1,
};

/* A user address space: a single TTBR0 L1 table and its mappings. */
class AddrSpace {
 public:
  uint64_t* l1 = nullptr;

  [[nodiscard]] KStatus create();

  /* Map one 4K page. |pa| is a physical address stored in the PTE.
   * |soft| carries PTE_SOFT_* markers (e.g. SHARED for MAP_SHARED). */
  [[nodiscard]] KStatus map_page(uintptr_t va, uintptr_t pa, unsigned flags,
                                 uint64_t soft = 0)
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

  /* Resolve a COW or stack-growth fault; Fatal kills the process. */
  [[nodiscard]] VmmFault handle_fault(uintptr_t far, uint64_t esr);

  /*
   * Ensure |va|'s page is privately writable (grow stack / break COW).
   * Used by UAccess::copyout so kernel writes do not see R/O COW PTEs.
   */
  [[nodiscard]] KStatus make_writable(uintptr_t va)
      pre((va & 4095u) == 0)
      pre(l1 != nullptr);

  /* True if |va| lies in the growable user stack window. */
  [[nodiscard]] static bool stack_growable(uintptr_t va);

  /* Map one demand-zero page at |va| if it is an unmapped stack address. */
  [[nodiscard]] KStatus grow_stack(uintptr_t va)
      pre((va & 4095u) == 0)
      pre(l1 != nullptr);
};

static_assert(KernelObject<AddrSpace>);

namespace Vmm {
void init();
}

