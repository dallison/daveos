#pragma once

#include "kresult.h"
#include "spinlock.h"

#include <cstdint>

/*
 * Kernel direct map (TTBR1, KERNEL_VA_BASE + PA). Boot maps RAM as 1 GiB
 * blocks. memfd_secret removes individual frames from that map so the kernel
 * cannot read them through phys_to_virt. User page tables still point at the
 * same physical frame.
 *
 * One process-wide object. init() runs once, after pmm.init().
 */
class DirectMap {
 public:
  DirectMap() = default;
  DirectMap(const DirectMap&) = delete;
  DirectMap& operator=(const DirectMap&) = delete;

  /* Register the free-path hook that puts a secret frame back. */
  void init();

  /* Drop |page| (a kernel VA returned by pmm.alloc) from the direct map.
   * The frame stays allocated. False if a page-table page cannot be allocated
   * or the address is not a normal RAM block. */
  [[nodiscard]] bool hide(void* page);

  /* Put a page hidden by hide() back into the direct map. */
  void reveal(void* page);

  /* True when the direct-map leaf for |pa| is invalid. */
  [[nodiscard]] bool is_hidden(uintptr_t pa) const;

 private:
  /* TTBR1 L1 is one entry per 1 GiB (T1SZ=25). A live block is replaced by a
   * table that maps the same addresses, then the TLB is invalidated, so the
   * kernel keeps executing out of that block. Only the secret frame's 4 KiB
   * leaf is cleared. */
  static constexpr uint64_t kPteTypeMask = 0x3;
  static constexpr uint64_t kPteBlock = 0x1;
  static constexpr uint64_t kPteTable = 0x3;
  static constexpr uint64_t kPtePage = 0x3;
  static constexpr uint64_t kAttrIndexShift = 2;
  static constexpr uint64_t kAttrNormal = 1;
  static constexpr int kL1Bits = 30;
  static constexpr int kL2Bits = 21;
  static constexpr uint64_t kGiB = uint64_t{1} << kL1Bits;
  static constexpr uint64_t kTwoMiB = uint64_t{1} << kL2Bits;
  static constexpr uint64_t kEntries = 512;
  /* Bits [47:12] hold an output address. */
  static constexpr uint64_t kOa47_12 = (uint64_t{0xfffffffff} << 12);

  class Guard {
   public:
    explicit Guard(const DirectMap& map);
    ~Guard();
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;

   private:
    const DirectMap& map_;
  };

  [[nodiscard]] static uint64_t attrs_of(uint64_t entry);
  [[nodiscard]] static bool normal_block(uint64_t entry);
  [[nodiscard]] static uint64_t* table_va(uint64_t entry);
  static void publish_table(volatile uint64_t* slot, void* table);

  /* Turn L1[idx] from a 1 GiB block into 512 2 MiB blocks. */
  [[nodiscard]] bool split_l1(uint64_t idx);
  /* Turn the 2 MiB block covering |pa| into 512 4 KiB pages. */
  [[nodiscard]] bool split_l2(uintptr_t pa);
  [[nodiscard]] uint64_t* l3_slot(uintptr_t pa) const;
  /* If every leaf in the 2 MiB (and then 1 GiB) is visible again, restore
   * the block mapping and hand the table pages back to the caller to free. */
  void collapse_visible(uintptr_t pa, void** free_l3, void** free_l2);

  void show(void* page);

  mutable TicketLock lock_;
};

static_assert(KernelObject<DirectMap>);

extern DirectMap directmap;
