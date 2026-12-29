#include "safety.h"

#include <stdio.h>

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif

void safety_iommu_init() {
#if DAVEOS_CONFIG_SAFETY
  printf("safety: pi4 has no useful SMMU; SD DMA, GENET, and Wi-Fi stay off\n");
#endif
}

void safety_dma_allow(uintptr_t, size_t) {}
void safety_smmu_map(uintptr_t, size_t) {}
void safety_smmu_unmap(uintptr_t, size_t) {}
void safety_smmu_poll() {}

bool safety_dma_allowed() {
#if DAVEOS_CONFIG_SAFETY
  return false;
#else
  return true;
#endif
}
