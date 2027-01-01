#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>

/*
 * User virtual layout (48-bit VA, TCR T0SZ=16; see kernel/mm/pgtable.h):
 *
 *   0x0000000000400000  Linux static non-PIE ELF (ET_EXEC, accepted from 0x10000)
 *   0x0000000080000000  DaveOS ELF base (USER_CODE_BASE) / sigtramp / brk / DSO
 *   …                   anon mmap / worker stacks: free holes below the stack
 *   TASK_SIZE-8MiB      stack limit (grows down toward here)
 *   TASK_SIZE           stack top (exclusive; initial SP) = USER_VA_MAX
 *
 * There are no separate brk/mmap/DSO size windows: brk grows until it would
 * collide with another mapping, and mmap/DynLoad search free holes in
 * [USER_VA_MIN, USER_STACK_LIMIT). Kernel lives in the high half
 * (KERNEL_VA_BASE + PA). User roots hold only explicit user mappings.
 *
 * Anonymous brk/mmap/stack use the shared zero page with COW; fork shares
 * frames copy-on-write. Vmm::handle_fault resolves COW and stack growth.
 */

inline constexpr uint64_t USER_CODE_BASE = UINT64_C(0x80000000);
/*
 * Fixed pages sit at 0x88000000 so ELF text/data may use the first 128 MiB
 * (AdAstra / protobuf / abseil need more than the old 32 MiB window).
 * Legacy name: signal LR targets __kernel_rt_sigreturn inside the vDSO.
 */
inline constexpr uint64_t USER_SIGTRAMP_BASE = UINT64_C(0x88000000);
/* RX page: worker thread trampoline (tls_init → fn → tls_fini → THREAD_EXIT). */
inline constexpr uint64_t USER_THREAD_TRAMP_BASE = UINT64_C(0x88001000);
/* AT_PHDR copy: USER_AUX_PHDR_BASE 0x88002000 (kernel/proc/auxv.h). */
/* See kernel/boot/vdso.h: USER_VVAR_BASE 0x88003000, USER_VDSO_BASE 0x88004000. */

/*
 * Preferred bump starts (not hard ceilings). brk begins at USER_HEAP_BASE;
 * DynLoad / ld-daveos prefer USER_DSO_BASE; anon mmap prefers USER_MMAP_BASE.
 */
inline constexpr uint64_t USER_HEAP_BASE = UINT64_C(0x88010000);
inline constexpr uint64_t USER_DSO_BASE = UINT64_C(0x90000000);
inline constexpr uint64_t USER_MMAP_BASE = UINT64_C(0xa0000000);
/* Default user stack for THREAD_CREATE workers (growable main stack is separate). */
inline constexpr uint64_t USER_THREAD_STACK_SIZE = UINT64_C(256) * 1024u;

/*
 * High growable user stack at the top of the 48-bit user half: SP starts at
 * USER_STACK_TOP and faults map pages down to USER_STACK_LIMIT (guard —
 * access at/below limit is fatal).
 */
inline constexpr uint64_t USER_STACK_TOP = UINT64_C(1) << 48; /* TASK_SIZE */
inline constexpr uint64_t USER_STACK_MAX = UINT64_C(8) * 1024u * 1024u; /* 8 MiB */
inline constexpr uint64_t USER_STACK_LIMIT = USER_STACK_TOP - USER_STACK_MAX;
inline constexpr unsigned USER_STACK_INIT_PAGES = 1u;

/*
 * Lowest user VA the kernel accepts (copyin/copyout, ELF entry and segments,
 * mprotect). Linux static non-PIE binaries link at 0x400000; 0x10000 is the
 * same NULL-guard floor Linux uses (mmap_min_addr).
 */
inline constexpr uint64_t USER_VA_MIN = UINT64_C(0x10000);
/*
 * Highest end address of an ET_EXEC PT_LOAD segment. Segments must stay below
 * the fixed sigtramp/vDSO/heap pages so an image cannot overlap them.
 */
inline constexpr uint64_t USER_ELF_END = USER_SIGTRAMP_BASE;
inline constexpr uint64_t USER_VA_MAX = USER_STACK_TOP;

inline constexpr unsigned VMM_PAGE_RX_EL0 = 1u;
inline constexpr unsigned VMM_PAGE_RW_EL0 = 2u;
inline constexpr unsigned VMM_PAGE_R_EL0 = 3u;
/* PROT_NONE: mapped, no EL0 access (AP=00); the kernel still sees it. */
inline constexpr unsigned VMM_PAGE_NONE_EL0 = 4u;
/* PROT_WRITE|PROT_EXEC: EL0 read, write, and execute. */
inline constexpr unsigned VMM_PAGE_RWX_EL0 = 5u;

inline constexpr bool vmm_prot_wants_write(unsigned prot) {
  return prot == VMM_PAGE_RW_EL0 || prot == VMM_PAGE_RWX_EL0;
}
/* Mapping marks for AddrSpace::map_page (the arch stores them in the PTE). */
inline constexpr unsigned VMM_MARK_SHARED = 1u; /* MAP_SHARED: fork does not copy-on-write it */
inline constexpr unsigned VMM_MARK_LOCKED = 2u; /* mlock: private, no demand or COW path */
inline constexpr unsigned VMM_MARK_DEVICE = 4u; /* Device-nGnRnE MMIO: non-exec, not PMM-owned */

enum class VmmFault : uint8_t {
  Handled = 0,
  Fatal = 1,
  Oom = 2,
};

/* One coalesced run of populated user pages (low to high). */
struct VmMappedRange {
  uintptr_t start = 0;
  uintptr_t end = 0; /* exclusive */
  unsigned prot = 0; /* VMM_PAGE_RX_EL0 / VMM_PAGE_RW_EL0 / VMM_PAGE_R_EL0 */
  bool shared = false;
};

/* Return false to stop the walk. */
using VmRangeFn = bool (*)(const VmMappedRange& range, void* arg);

/* Fault / map policy for RT-locked address spaces. */
struct VmPolicy {
  bool allow_stack_grow = true;
  bool allow_cow = true;
  bool lock_future = false; /* new anon maps are populated + locked */
  bool lock_on_fault = false; /* MCL_ONFAULT: lock a page when it faults */
};

/* A user address space: one page-table root (kernel/mm/pgtable.h) and its VMAs. */
class AddrSpace {
 public:
  AddrSpace() = default;
  AddrSpace(const AddrSpace&) = delete;
  AddrSpace& operator=(const AddrSpace&) = delete;

  uint64_t* root = nullptr;

  [[nodiscard]] KStatus create();

  /* Map one 4K page. |pa| is the physical frame the leaf maps.
   * |marks| is VMM_MARK_* (e.g. SHARED for MAP_SHARED). */
  [[nodiscard]] KStatus map_page(uintptr_t va, uintptr_t pa, unsigned flags,
                                 unsigned marks = 0)
      pre((va & 4095u) == 0)
      pre((pa & 4095u) == 0)
      pre(root != nullptr);

  [[nodiscard]] bool mapped(uintptr_t va) const pre(root != nullptr);

  /* True when |va| has a frame of its own. A demand-zero page that still
   * reads through the shared zero page is mapped but not resident. */
  [[nodiscard]] bool resident(uintptr_t va) const pre(root != nullptr);

  /* Install a demand-zero leaf without changing the enclosing VMA. */
  [[nodiscard]] KStatus map_zero_page(uintptr_t va, unsigned flags)
      pre((va & 4095u) == 0)
      pre(root != nullptr);

  /* Unmap and unref the frame at |va| (no-op if unmapped). */
  void unmap_page(uintptr_t va) pre((va & 4095u) == 0);

  /*
   * Map [va, va+len). Default: demand-zero + COW on write for RW.
   * With |locked|, RW pages get exclusive zeroed frames and VMM_MARK_LOCKED
   * (no later COW / demand path). |len| page-aligned; fails if any page mapped.
   */
  /*
   * |account| marks the VMA for commit accounting (mmap and brk).
   * |noreserve| is MAP_NORESERVE: the VMA is never charged.
   */
  [[nodiscard]] KStatus map_anon(uintptr_t va, size_t len, unsigned flags,
                                 bool locked = false, bool account = false,
                                 bool noreserve = false)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0)
      pre(len > 0);

  /* Unmap [va, va+len). |len| must be page-aligned. */
  void unmap_range(uintptr_t va, size_t len)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0);

  /*
   * Change EL0 permissions on an already-mapped page / range. Keeps the
   * physical frame and SHARED/LOCKED marks; drops COW markers (pages
   * are assumed populated). Fails with Nomem if any page is unmapped,
   * and changes nothing in that case.
   */
  [[nodiscard]] KStatus protect_page(uintptr_t va, unsigned flags)
      pre((va & 4095u) == 0)
      pre(root != nullptr);
  [[nodiscard]] KStatus protect_range(uintptr_t va, size_t len, unsigned flags)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0)
      pre(len > 0);

  /* COW-share every user page from |src| into this (fresh) address space.
   * Locked pages are eagerly copied so the parent stays privately writable. */
  [[nodiscard]] KStatus clone_from(AddrSpace& src) pre(src.root != nullptr);

  /* CLONE_VM: point at the same page tables and mutable VMA list. */
  void share_from(const AddrSpace& src) pre(src.root != nullptr)
      pre(root == nullptr);
  [[nodiscard]] bool shared() const { return state_ && state_->refs > 1; }

  /* Drop this handle. Only the last one frees tables and mapped pages. */
  void destroy();

  /* Frames this address space references, from its page tables. */
  struct Census {
    size_t local_pages = 0;  /* leaf frames with refcount 1 */
    size_t shared_pages = 0; /* leaf frames with refcount > 1 (not zero) */
    size_t zero_pages = 0;   /* leaves that map the shared zero page */
    size_t table_pages = 0;  /* L1/L2/L3 table frames */
  };
  void census(Census* out) const pre(out != nullptr);

  /* Steal |other|'s tables (destroys any prior mapping in this). */
  void take_from(AddrSpace& other);

  /* Exchange page tables / VMA lists without destroying either side. */
  void swap(AddrSpace& other);

  /* No-op if root is null (kernel-only / destroyed spaces). */
  void activate() const;

  static void activate_kernel();

  /* Resolve a COW or stack-growth fault; Fatal kills the process. */
  [[nodiscard]] VmmFault handle_fault(uintptr_t far, uint64_t esr,
                                      VmPolicy policy = {});

  /*
   * Ensure |va|'s page is privately writable (grow stack / break COW).
   * Used by UAccess::copyout so kernel writes do not see R/O COW mappings.
   */
  [[nodiscard]] KStatus make_writable(uintptr_t va, VmPolicy policy = {})
      pre((va & 4095u) == 0)
      pre(root != nullptr);

  /* Allocate private frames for demand-zero writable pages in the range. */
  [[nodiscard]] KStatus prefault_writable(uintptr_t va, size_t len)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0);

  /* Mark one private writable page LOCKED. False if it was not lockable. */
  [[nodiscard]] bool lock_fresh_page(uintptr_t va) pre((va & 4095u) == 0);

  /*
   * ptrace POKE: make |va|'s frame private so the kernel may write it while
   * EL0 keeps its protection (text stays R+X). A frame another address
   * space also holds (COW data, or text a fork shares by reference count)
   * gets a private copy; a sole or MAP_SHARED frame is left in place.
   */
  [[nodiscard]] KStatus force_private(uintptr_t va)
      pre((va & 4095u) == 0)
      pre(root != nullptr);

  /* True if |va| lies in the growable user stack window. */
  [[nodiscard]] static bool stack_growable(uintptr_t va);

  /* Map one demand-zero page at |va| if it is an unmapped stack address. */
  [[nodiscard]] KStatus grow_stack(uintptr_t va, bool locked = false)
      pre((va & 4095u) == 0)
      pre(root != nullptr);

  /*
   * Prefault + lock [va, va+len). Unmapped stack pages are grown first.
   * On success |*newly_locked| is the number of pages that gained LOCKED.
   */
  [[nodiscard]] KStatus lock_range(uintptr_t va, size_t len,
                                   size_t* newly_locked)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0)
      pre(len > 0)
      pre(newly_locked != nullptr);

  /* Clear LOCKED on mapped pages in range; |*unlocked| = pages cleared. */
  [[nodiscard]] KStatus unlock_range(uintptr_t va, size_t len, size_t* unlocked)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0)
      pre(unlocked != nullptr);

  /* Prefault+lock every currently mapped user page; returns newly locked count. */
  [[nodiscard]] KStatus lock_all_mapped(size_t* newly_locked)
      pre(newly_locked != nullptr);

  /* Lock private pages that already have their own frame. Zero pages stay
   * demand-zero. |*newly_locked| counts pages that gained LOCKED. */
  [[nodiscard]] KStatus lock_resident(size_t* newly_locked)
      pre(newly_locked != nullptr);

  /* Drop private page contents back to demand-zero. Shared and locked
   * pages are left alone. The range must already be mapped. */
  [[nodiscard]] KStatus discard_private(uintptr_t va, size_t len)
      pre((va & 4095u) == 0)
      pre((len & 4095u) == 0);

  /* Clear LOCKED on every mapped user page. */
  [[nodiscard]] KStatus unlock_all_mapped(size_t* unlocked)
      pre(unlocked != nullptr);

  /* Map+lock [USER_STACK_TOP-bytes, USER_STACK_TOP). */
  [[nodiscard]] KStatus commit_stack(size_t bytes, size_t* newly_locked)
      pre(newly_locked != nullptr);

  /*
   * Populated mappings, coalesced while VA, protection, and MAP_SHARED match.
   * Unmapped demand holes are omitted. No-op if this space has no L1.
   */
  void for_each_mapped_range(VmRangeFn fn, void* arg) const;

  /*
   * Record [start, end) as a mapping, including pages with no mapping yet
   * (the growable stack). Adjacent records with the same prot and shared
   * bit merge. A note fully inside an existing record of the same prot
   * is left alone so a stack fault does not split the reservation.
   */
  [[nodiscard]] KStatus note_vma(uintptr_t start, uintptr_t end, unsigned prot,
                                 bool shared, bool account = false,
                                 bool noreserve = false)
      pre(root != nullptr);

  /* Bytes of writable private accounted VMAs that are not MAP_NORESERVE. */
  [[nodiscard]] size_t committed() const;

  /*
   * How committed() would change if [start, end) took |prot|.
   * Positive means a new charge.
   */
  [[nodiscard]] int64_t commit_delta(uintptr_t start, uintptr_t end,
                                    unsigned prot) const;

  /* Protection and optional exclusive end of the VMA, or 0 if none. */
  [[nodiscard]] unsigned prot_at(uintptr_t va, uintptr_t* end = nullptr) const;

  /* Change the recorded protection. Page tables are left alone. */
  void change_vma_prot(uintptr_t start, uintptr_t end, unsigned prot);

  /*
   * Drop VMA coverage for [start, end). Page tables are unchanged.
   * False if a split could not be allocated; the list is then unchanged
   * for that record.
   */
  bool forget_vma(uintptr_t start, uintptr_t end);

  /* Recorded VMAs, low to high, including unmapped holes inside them. */
  void for_each_vma(VmRangeFn fn, void* arg) const;

  /*
   * First page-aligned hole of |len| bytes in [start, end). Skips existing
   * VMAs. Returns 0 if none fits. |start|/|end|/|len| should be page-aligned;
   * |end| is exclusive and must be <= USER_STACK_LIMIT for mmap use.
   */
  [[nodiscard]] uintptr_t find_hole(uintptr_t start, uintptr_t end,
                                    size_t len) const;

 private:
  struct VmArea {
    uintptr_t start = 0;
    uintptr_t end = 0;
    unsigned prot = 0;
    bool shared = false;
    bool account = false;   /* mmap/brk reservation counts toward commit */
    bool noreserve = false; /* MAP_NORESERVE: do not charge this VMA */
    VmArea* next = nullptr;
  };
  struct State {
    size_t refs = 1;
    VmArea* head = nullptr;
  };
  State* state_ = nullptr;
  [[nodiscard]] VmArea* vmas() const { return state_ ? state_->head : nullptr; }

  void free_vmas();
  [[nodiscard]] KStatus copy_vmas(const AddrSpace& src);
  void set_vma_prot(uintptr_t start, uintptr_t end, unsigned prot);
  void coalesce_vmas();
};

static_assert(KernelObject<AddrSpace>);

namespace Vmm {
void init();
}

