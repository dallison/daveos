#pragma once

#include <cstdint>

/*
 * Kernel direct map (TTBR1, KERNEL_VA_BASE + PA). Boot maps RAM as 1 GiB
 * blocks. memfd_secret removes individual frames from that map so the kernel
 * cannot read them through phys_to_virt. User page tables still point at the
 * same physical frame.
 */

/* Register the free-path hook. Call once after pmm.init(). */
void directmap_init();

/* Drop |page| (a kernel VA returned by pmm.alloc) from the direct map.
 * The frame stays allocated. False if a page-table page cannot be allocated
 * or the address is not a normal RAM block. */
[[nodiscard]] bool directmap_hide(void* page);

/* True when the direct-map leaf for |pa| is invalid. */
[[nodiscard]] bool directmap_is_hidden(uintptr_t pa);
