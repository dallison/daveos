#ifndef DAVEOS_VMM_H_
#define DAVEOS_VMM_H_

#include <stddef.h>
#include <stdint.h>

/*
 * User virtual layout (TTBR0, low 39-bit half):
 *   0x80000000  user ELF / stack (see USER_*).
 *
 * Kernel lives on TTBR1 (KERNEL_VA_BASE + PA). User L1 tables are empty
 * aside from explicit user mappings — no identity clone.
 */

#define USER_CODE_BASE 0x80000000UL
/* RX page with movz x16,#SIGRETURN; svc #0 — LR target after a caught signal. */
#define USER_SIGTRAMP_BASE 0x8000f000UL
#define USER_STACK_BASE 0x80010000UL
#define USER_STACK_PAGES 2u
#define USER_STACK_TOP (USER_STACK_BASE + USER_STACK_PAGES * 4096u)

/* brk heap grows up from here; mmap bump-allocates from USER_MMAP_BASE. */
#define USER_HEAP_BASE 0x80020000UL
#define USER_HEAP_MAX 0x81000000UL
#define USER_MMAP_BASE 0x81000000UL
#define USER_MMAP_END 0x82000000UL

#define USER_VA_MIN USER_CODE_BASE

#define VMM_PAGE_RX_EL0 1u
#define VMM_PAGE_RW_EL0 2u
#define VMM_PAGE_R_EL0 3u

/* A user address space: a single TTBR0 L1 table and its mappings. */
class AddrSpace {
 public:
  uint64_t* l1 = nullptr;

  /* Allocate an empty user L1 table. Returns 0 on success. */
  int create();

  /* Map one 4K page. |pa| is a physical address stored in the PTE. */
  int map_page(uintptr_t va, uintptr_t pa, unsigned flags);

  /* True if |va| has a live L3 page PTE. */
  bool mapped(uintptr_t va) const;

  /* Unmap and free the frame at |va| (no-op if unmapped). */
  void unmap_page(uintptr_t va);

  /*
   * Allocate zeroed frames and map [va, va+len). |len| must be page-aligned.
   * Fails if any page in the range is already mapped.
   */
  int map_anon(uintptr_t va, size_t len, unsigned flags);

  /* Unmap [va, va+len). |len| must be page-aligned. */
  void unmap_range(uintptr_t va, size_t len);

  /* Deep-copy every user page from |src| into this (fresh) address space. */
  int clone_from(const AddrSpace& src);

  /* Free all tables and mapped pages; leaves l1 == nullptr. */
  void destroy();

  /* Steal |other|'s tables (destroys any prior mapping in this). */
  void take_from(AddrSpace& other);

  /* Make this address space current on TTBR0. */
  void activate() const;

  /* Switch TTBR0 to the empty kernel user table. */
  static void activate_kernel();

  static uint64_t* kernel_l1();
};

namespace Vmm {
void init();
}

#endif /* DAVEOS_VMM_H_ */
