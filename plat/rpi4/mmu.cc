#include "board.h"
#include "mmu.h"

#include <stdint.h>
#include <string.h>

/*
 * Shared L1 for TTBR1 (high half) and early TTBR0 identity.
 *
 * High VAs are KERNEL_VA_BASE + PA, so L1 index is PA >> 30 (1 GiB blocks):
 *
 *   L1[0..]  RAM                 Normal WB
 *   L1[3]    PA 0xc0000000–4GiB  Device (BCM2711 low-peripheral window:
 *                                UART/SDHCI at 0xfe…, GIC at 0xff…)
 *
 * Index 0xfe is *not* PA 0xfe000000 — that PA lives in block 3. Mapping
 * L1[0xfe] as Device left UART on the Normal L1[3] entry and garbled TX.
 *
 * Low-peripheral mode remaps the RAM that would sit at 0xc0000000 up to
 * 0x4_00000000, so treating all of block 3 as Device is correct.
 */

#define PTE_BLOCK (UINT64_C(1) << 0)
#define PTE_ATTR_DEVICE (UINT64_C(0) << 2)
#define PTE_ATTR_NORMAL (UINT64_C(1) << 2)
#define PTE_AF (UINT64_C(1) << 10)
#define PTE_OSH (UINT64_C(2) << 8) /* Outer Shareable — preferred for Device */
#define PTE_ISH (UINT64_C(3) << 8)
#define PTE_UXN (UINT64_C(1) << 54)
#define PTE_PXN (UINT64_C(1) << 53)

#define GiB (UINT64_C(1) << 30)
#define TwoMiB (UINT64_C(2) << 20)

/* BCM2711 low-peripheral MMIO / GIC live at 0xfc000000..0x100000000 (the top
 * 64 MiB of L1[3]). The bottom 960 MiB of L1[3] (0xc0000000..0xfc000000) is
 * normal RAM on 4 GiB and 8 GiB Pi 4 boards, so L1[3] is split at 2 MiB
 * granularity via |mmu_periph_l2|. */
#define RPI4_PERIPH_L1_INDEX (UINT64_C(0xc0000000) / GiB)
#define RPI4_PERIPH_L2_FIRST ((UINT64_C(0xfc000000) - UINT64_C(0xc0000000)) / TwoMiB)

#define PTE_TABLE ((UINT64_C(1) << 0) | (UINT64_C(1) << 1))

alignas(4096) static uint64_t mmu_periph_l2[512];

extern "C" {
extern uint64_t mmu_l1_table[];
extern uint64_t mmu_boot_user_l0[];
extern uint64_t mmu_empty_user_l1[];
void mmu_enable(uint64_t phys_ttbr0_l0, uint64_t phys_ttbr1_l1);
void mmu_switch_ttbr0(uint64_t phys_l0);
void mmu_clean_page(uint64_t page_pa);
}

void Mmu::init() {
  uint64_t* l1 = mmu_l1_table;
  uint64_t* l0 = mmu_boot_user_l0;
  uint64_t* empty = mmu_empty_user_l1;
  uint64_t* l2 = mmu_periph_l2;

  for (int i = 0; i < 512; i++) {
    l1[i] = 0;
    l0[i] = 0;
  }

  const uint64_t nblocks = (BOARD_RAM_MAP_MAX + GiB - 1u) / GiB;
  for (uint64_t i = 0; i < nblocks; i++) {
    if (i >= 512u || i == RPI4_PERIPH_L1_INDEX) {
      continue;
    }
    l1[i] = (i * GiB) | PTE_BLOCK | PTE_AF | PTE_ISH | PTE_ATTR_NORMAL | PTE_UXN;
  }

  /* L1[3] = 0xc0000000..0x100000000:
   *   L2[0..479]   = 0xc0000000..0xfc000000 (960 MiB) Normal WB RAM
   *   L2[480..511] = 0xfc000000..0x100000000 (64 MiB) Device-nGnRnE MMIO/GIC */
  const uint64_t l3_base = RPI4_PERIPH_L1_INDEX * GiB;
  for (uint64_t i = 0; i < 512; i++) {
    const uint64_t pa = l3_base + i * TwoMiB;
    if (i < RPI4_PERIPH_L2_FIRST) {
      l2[i] = pa | PTE_BLOCK | PTE_AF | PTE_ISH | PTE_ATTR_NORMAL | PTE_UXN;
    } else {
      l2[i] = pa | PTE_BLOCK | PTE_AF | PTE_OSH | PTE_ATTR_DEVICE | PTE_UXN |
              PTE_PXN;
    }
  }
  l1[RPI4_PERIPH_L1_INDEX] = reinterpret_cast<uintptr_t>(l2) | PTE_TABLE;
  mmu_clean_page(reinterpret_cast<uintptr_t>(l2));

  /* PCIe outbound window (CPU 0x6_0000_0000). One 1 GiB device block. */
  static_assert(BOARD_PCIE_MMIO32_BASE_PHYS % GiB == 0);
  const uint64_t pcie_l1 = BOARD_PCIE_MMIO32_BASE_PHYS / GiB;
  l1[pcie_l1] = BOARD_PCIE_MMIO32_BASE_PHYS | PTE_BLOCK | PTE_AF | PTE_OSH |
                PTE_ATTR_DEVICE | PTE_UXN | PTE_PXN;

  l0[0] = reinterpret_cast<uintptr_t>(l1) | PTE_TABLE;
  memset(empty, 0, 4096);
  mmu_clean_page(reinterpret_cast<uintptr_t>(empty));
  mmu_enable(reinterpret_cast<uintptr_t>(l0), reinterpret_cast<uintptr_t>(l1));
}

void Mmu::drop_identity() {
  switch_user_ttbr(
      virt_to_phys(reinterpret_cast<uintptr_t>(mmu_empty_user_l1)));
}

void Mmu::switch_user_ttbr(uint64_t phys_l1) { mmu_switch_ttbr0(phys_l1); }

Mmu mmu;

extern "C" void mmu_init(void) { mmu.init(); }

extern "C" void mmu_drop_identity(void) { mmu.drop_identity(); }
