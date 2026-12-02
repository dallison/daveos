#pragma once

/*
 * Kernel services exported to ET_DYN .ko modules (resolved by Kmod).
 * Prefer C++ NetDevice registration over the old C ops tables.
 */
#include "block.h"
#include "loaded_device.h"
#include "net.h"
#include "usb_api.h"

#include <cstddef>
#include <cstdint>

extern "C" {

void daveos_kmod_log(const char* msg);

/* Arch memory barrier (AArch64 dmb ish via cpu_memory_barrier). */
void daveos_memory_barrier(void);

void* daveos_pmm_alloc(void);
void daveos_pmm_free(void* page);
uintptr_t daveos_virt_to_phys(uintptr_t va);
uintptr_t daveos_phys_to_virt(uintptr_t pa);

uintptr_t daveos_virtio_mmio_base(void);
uint32_t daveos_virtio_mmio_size(void);
uint32_t daveos_virtio_mmio_count(void);
uint32_t daveos_virtio_irq_base(void);

int daveos_irq_register(uint32_t irq, void (*handler)(void*), void* arg);
void daveos_unregister_irq(uint32_t irq);
void daveos_gic_enable_irq(uint32_t irq);

/* Take ownership of a NetDevice allocated in the module (delete on remove). */
int daveos_net_add(NetDevice* dev);
void daveos_net_remove(const char* name);

/* Deliver a received Ethernet frame (L2) into the IPv4/ARP input path. */
void daveos_net_rx(NetDevice* dev, const uint8_t* data, size_t len);

void* daveos_malloc(size_t n);
void daveos_free(void* p);

/* Register a block driver. Takes ownership even on failure. Nonzero on error. */
int daveos_block_add(BlockDriver* drv);
void daveos_block_remove(const char* name);

}  // extern "C"
