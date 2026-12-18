#pragma once

#include <cstddef>
#include <cstdint>

/*
 * Physical RAM regions used by PMM.
 *
 * Early boot maps up to BOARD_RAM_MAP_MAX as Normal (TTBR1). PhysMem::init
 * then discovers all usable RAM banks from (in order): FDT /memory nodes
 * (minus FDT memreserve blocks and no-map /reserved-memory ranges),
 * daveos.ram_mb= on the cmdline, or BOARD_RAM_SIZE as a last resort.
 * Disjoint banks (e.g. Raspberry Pi 4 around the VideoCore GPU carve-out and
 * BCM2711 low-peripheral window) are preserved as separate regions.
 */
namespace PhysMem {

struct Region {
  uintptr_t base;
  uintptr_t end; /* exclusive */
};

constexpr size_t kMaxRegions = 16;

void init(uintptr_t dtb_pa);

[[nodiscard]] size_t region_count();
[[nodiscard]] Region region(size_t index);
[[nodiscard]] Region dtb_phys_range();

[[nodiscard]] uintptr_t base_phys();
[[nodiscard]] uintptr_t end_phys(); /* exclusive span end across all banks */
[[nodiscard]] size_t size_bytes();  /* sum of usable bytes across all banks */

[[nodiscard]] bool contains_phys(uintptr_t pa);
[[nodiscard]] bool contains_phys_range(uintptr_t pa, size_t len);
[[nodiscard]] bool contains_virt(uintptr_t va);

}  // namespace PhysMem
