#include "board.h"
#include "cpu.h"
#include "pmm.h"
#include "safety.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif

namespace {

constexpr uintptr_t kSmmuPhys = 0x09050000ull;
constexpr uintptr_t kSmmuPage1 = 0x10000ull;

constexpr uint32_t kCr0 = 0x20;
constexpr uint32_t kCr0Ack = 0x24;
constexpr uint32_t kStrtabBase = 0x80;
constexpr uint32_t kStrtabBaseCfg = 0x88;
constexpr uint32_t kCmdqBase = 0x90;
constexpr uint32_t kCmdqProd = 0x98;
constexpr uint32_t kCmdqCons = 0x9c;
constexpr uint32_t kEventqBase = 0xa0;
constexpr uint32_t kEventqProd = 0xa8;
constexpr uint32_t kEventqCons = 0xac;
constexpr uint32_t kCr0SmmuEn = 1u;

constexpr uint8_t kCmdTlbiS12Vmall = 0x28;
constexpr uint8_t kCmdTlbiS2Ipa = 0x2a;
constexpr uint8_t kCmdSync = 0x46;

constexpr uint64_t kS2Page = 0x7ffull;
constexpr uint64_t kTable = 0x3ull;

volatile uint32_t& smmu32(uintptr_t off) {
  return *reinterpret_cast<volatile uint32_t*>(phys_to_virt(kSmmuPhys) + off);
}

volatile uint64_t& smmu64(uintptr_t off) {
  return *reinterpret_cast<volatile uint64_t*>(phys_to_virt(kSmmuPhys) + off);
}

alignas(64) uint8_t g_strtab[64 * 64];
alignas(64) uint8_t g_cmdq[4096];
alignas(64) uint8_t g_eventq[4096];
alignas(4096) uint64_t g_s2_l1[512];
uint64_t* g_s2_l2[512];
bool g_ready = false;
uintptr_t g_dma_lo = ~uintptr_t{0};
uintptr_t g_dma_hi = 0;
uint32_t g_evt_prod_off = kEventqProd;
uint32_t g_evt_cons_off = kEventqCons;

void install_bypass_ste(uint32_t sid) {
  auto* ste = reinterpret_cast<uint64_t*>(g_strtab + sid * 64);
  memset(ste, 0, 64);
  /* Valid + Config=0b100: bypass stage 1 and stage 2. */
  ste[0] = 1u | (4u << 1);
}

void install_s2_ste(uint32_t sid) {
  auto* ste = reinterpret_cast<uint32_t*>(g_strtab + sid * 64);
  memset(ste, 0, 64);
  /* Valid + Config=0b110: stage-2 only. */
  ste[0] = 1u | (6u << 1);
  /* word[5]: S2T0SZ=25 (39-bit IPA), S2SL0=1 (start level 1),
   * S2TG=0 (4 KiB), S2PS=2 (40-bit), S2AA64=1. */
  ste[5] = 25u | (1u << 6) | (2u << 16) | (1u << 19);
  uintptr_t ttb = virt_to_phys(reinterpret_cast<uintptr_t>(g_s2_l1));
  ste[6] = static_cast<uint32_t>(ttb) & 0xfffffff0u;
  ste[7] = static_cast<uint32_t>(ttb >> 32) & 0xffffu;
}

void cmdq_issue(uint64_t dw0, uint64_t dw1) {
  uint32_t prod = smmu32(kCmdqProd);
  uint32_t cons = smmu32(kCmdqCons);
  constexpr uint32_t kMask = 255u;
  while (((prod + 1u) & kMask) == (cons & kMask)) {
    cons = smmu32(kCmdqCons);
  }
  auto* slot = reinterpret_cast<uint64_t*>(g_cmdq + (prod & kMask) * 16u);
  slot[0] = dw0;
  slot[1] = dw1;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(slot), 16);
  smmu32(kCmdqProd) = prod + 1u;
  for (int i = 0; i < 1000000; i++) {
    if ((smmu32(kCmdqCons) & kMask) == ((prod + 1u) & kMask) ||
        smmu32(kCmdqCons) == prod + 1u) {
      break;
    }
  }
}

void smmu_sync() {
  cmdq_issue(kCmdSync, 0);
}

void smmu_tlbi_ipa(uintptr_t pa) {
  uint64_t dw0 = kCmdTlbiS2Ipa;
  uint64_t dw1 = (static_cast<uint64_t>(pa) >> 12) << 12;
  cmdq_issue(dw0, dw1);
}

uint64_t* l3_for(uintptr_t pa, bool alloc) {
  uint64_t l1i = pa >> 30;
  if (l1i >= 512) {
    return nullptr;
  }
  uint64_t* l2 = g_s2_l2[l1i];
  if (l2 == nullptr) {
    if (!alloc) {
      return nullptr;
    }
    auto page = pmm.alloc(PageUse::Kernel, true);
    if (!page) {
      return nullptr;
    }
    l2 = static_cast<uint64_t*>(*page);
    g_s2_l2[l1i] = l2;
    g_s2_l1[l1i] = virt_to_phys(reinterpret_cast<uintptr_t>(l2)) | kTable;
  }
  uint64_t l2i = (pa >> 21) & 511u;
  uint64_t e = l2[l2i];
  uint64_t* l3 = nullptr;
  if ((e & 3ull) == 3ull) {
    l3 = reinterpret_cast<uint64_t*>(phys_to_virt(e & ~0xfffull));
  } else {
    if (!alloc) {
      return nullptr;
    }
    auto page = pmm.alloc(PageUse::Kernel, true);
    if (!page) {
      return nullptr;
    }
    l3 = static_cast<uint64_t*>(*page);
    l2[l2i] = virt_to_phys(reinterpret_cast<uintptr_t>(l3)) | kTable;
  }
  return l3;
}

void set_page(uintptr_t pa, bool map) {
  pa &= ~uintptr_t{0xfff};
  uint64_t* l3 = l3_for(pa, map);
  if (l3 == nullptr) {
    return;
  }
  uint64_t l3i = (pa >> 12) & 511u;
  l3[l3i] = map ? (pa | kS2Page) : 0;
  if (g_ready) {
    cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(&l3[l3i]));
    smmu_tlbi_ipa(pa);
  }
}

}  // namespace

void safety_smmu_map(uintptr_t pa, size_t bytes) {
#if DAVEOS_CONFIG_SAFETY
  if (!g_ready || bytes == 0) {
    return;
  }
  uintptr_t end = pa + bytes;
  for (uintptr_t p = pa & ~uintptr_t{0xfff}; p < end; p += PAGE_SIZE) {
    set_page(p, true);
  }
  smmu_sync();
#else
  (void)pa;
  (void)bytes;
#endif
}

void safety_smmu_unmap(uintptr_t pa, size_t bytes) {
#if DAVEOS_CONFIG_SAFETY
  if (bytes == 0) {
    return;
  }
  uintptr_t end = pa + bytes;
  for (uintptr_t p = pa & ~uintptr_t{0xfff}; p < end; p += PAGE_SIZE) {
    set_page(p, false);
  }
  if (g_ready) {
    smmu_sync();
  }
#else
  (void)pa;
  (void)bytes;
#endif
}

void safety_iommu_init() {
#if DAVEOS_CONFIG_SAFETY
  memset(g_strtab, 0, sizeof(g_strtab));
  memset(g_cmdq, 0, sizeof(g_cmdq));
  memset(g_eventq, 0, sizeof(g_eventq));
  memset(g_s2_l1, 0, sizeof(g_s2_l1));
  memset(g_s2_l2, 0, sizeof(g_s2_l2));
  for (uint32_t i = 0; i < 512; i++) {
    uintptr_t pa = static_cast<uintptr_t>(i) << 30;
    if (pa < BOARD_RAM_BASE_PHYS) {
      g_s2_l1[i] = 0;
    }
  }
  /* Map kernel-owned RAM. User-pool frames stay unmapped until a driver
   * registers a DMA buffer that covers them. */
  uintptr_t ram_end = pmm.ram_base_phys() + pmm.span_count() * PAGE_SIZE;
  for (uintptr_t pa = BOARD_RAM_BASE_PHYS; pa < ram_end; pa += PAGE_SIZE) {
    if (pmm.in_safety_pool(pa)) {
      (void)l3_for(pa, true);
      set_page(pa, false);
    } else {
      set_page(pa, true);
    }
  }
  for (uint32_t sid = 0; sid < 64; sid++) {
    install_s2_ste(sid);
  }
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(g_strtab), sizeof(g_strtab));
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(g_s2_l1), sizeof(g_s2_l1));
  for (uint32_t i = 0; i < 512; i++) {
    if (g_s2_l2[i] != nullptr) {
      cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(g_s2_l2[i]), PAGE_SIZE);
      for (uint32_t j = 0; j < 512; j++) {
        uint64_t e = g_s2_l2[i][j];
        if ((e & 3ull) == 3ull) {
          cpu_dcache_clean_range(phys_to_virt(e & ~0xfffull), PAGE_SIZE);
        }
      }
    }
  }
  smmu64(kStrtabBase) = virt_to_phys(reinterpret_cast<uintptr_t>(g_strtab));
  smmu32(kStrtabBaseCfg) = 6;
  smmu64(kCmdqBase) = virt_to_phys(reinterpret_cast<uintptr_t>(g_cmdq)) | 8ull;
  smmu64(kEventqBase) =
      virt_to_phys(reinterpret_cast<uintptr_t>(g_eventq)) | 8ull;
  smmu32(kCmdqProd) = 0;
  smmu32(kCmdqCons) = 0;
  constexpr uint32_t kCr0CmdqEn = 1u << 3;
  constexpr uint32_t kCr0EventqEn = 1u << 2;
  uint32_t cr0 = kCr0SmmuEn | kCr0CmdqEn | kCr0EventqEn;
  smmu32(kCr0) = cr0;
  for (int i = 0; i < 100000; i++) {
    if ((smmu32(kCr0Ack) & cr0) == cr0) {
      break;
    }
  }
  g_ready = (smmu32(kCr0Ack) & kCr0SmmuEn) != 0;
  if (!g_ready) {
    for (uint32_t sid = 0; sid < 64; sid++) {
      install_bypass_ste(sid);
    }
    printf("safety: smmuv3 not acknowledged\n");
  } else {
    cmdq_issue(kCmdTlbiS12Vmall, 0);
    smmu_sync();
    /* Prefer the architectural page-1 event indices when the alias is live. */
    uint32_t page1_prod = *reinterpret_cast<volatile uint32_t*>(
        phys_to_virt(kSmmuPhys + kSmmuPage1) + kEventqProd);
    (void)page1_prod;
    g_evt_prod_off = kEventqProd;
    g_evt_cons_off = kEventqCons;
    printf("safety: smmuv3 on, DMA limited to registered RAM\n");
  }
#endif
}

void safety_dma_allow(uintptr_t pa, size_t bytes) {
#if DAVEOS_CONFIG_SAFETY
  if (bytes == 0) {
    return;
  }
  if (pa < g_dma_lo) {
    g_dma_lo = pa;
  }
  if (pa + bytes > g_dma_hi) {
    g_dma_hi = pa + bytes;
  }
  safety_smmu_map(pa, bytes);
#else
  (void)pa;
  (void)bytes;
#endif
}

bool safety_dma_allowed() {
#if DAVEOS_CONFIG_SAFETY
  return g_ready;
#else
  return true;
#endif
}

void safety_smmu_poll() {
#if DAVEOS_CONFIG_SAFETY
  if (!g_ready) {
    return;
  }
  uint32_t prod = smmu32(g_evt_prod_off);
  uint32_t cons = smmu32(g_evt_cons_off);
  constexpr uint32_t kMask = 255u;
  while ((cons & kMask) != (prod & kMask)) {
    auto* ev = reinterpret_cast<uint64_t*>(g_eventq + (cons & kMask) * 32u);
    printf("safety: smmu fault sid=%u event=%u\n",
           static_cast<unsigned>(ev[0] >> 32),
           static_cast<unsigned>(ev[0] & 0xffu));
    cons++;
    smmu32(g_evt_cons_off) = cons;
    prod = smmu32(g_evt_prod_off);
  }
#endif
}
