#include "safety.h"

#include <stdio.h>

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif

void safety_iommu_init() {
#if DAVEOS_CONFIG_SAFETY
  printf("safety: pi4 has no useful SMMU; PCI DMA, SD DMA, GENET and Wi-Fi stay off\n");
#else
  printf("iommu: pi4 has no PCI IOMMU; DMA unisolated\n");
#endif
}

// The VL805 uses the fixed PCIe inbound window, not an SMMU.
bool PciDma::attach(uint16_t) { return safety_dma_allowed(); }
bool PciDma::map(uint16_t, uintptr_t, size_t) { return safety_dma_allowed(); }
bool PciDma::detach(uint16_t) { return true; }
void safety_smmu_poll() {}

bool safety_dma_allowed() {
#if DAVEOS_CONFIG_SAFETY
  return false;
#else
  return true;
#endif
}
