#pragma once

#include <cstddef>
#include <cstdint>

/*
 * Physical RAM window used by PMM.
 *
 * Early boot maps up to BOARD_RAM_MAP_MAX as Normal (TTBR1). PhysMem::init
 * then picks the usable size from (in order): FDT /memory nodes,
 * daveos.ram_mb= on the cmdline, or BOARD_RAM_SIZE as a last resort.
 */
namespace PhysMem {

void init(uintptr_t dtb_pa);

[[nodiscard]] uintptr_t base_phys();
[[nodiscard]] uintptr_t end_phys(); /* exclusive */
[[nodiscard]] size_t size_bytes();

[[nodiscard]] bool contains_phys(uintptr_t pa);
[[nodiscard]] bool contains_virt(uintptr_t va);

}  // namespace PhysMem
