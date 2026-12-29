#pragma once

#include <stdint.h>

/*
 * Portable interrupt-controller interface. Implemented by arch/<isa>/ (AArch64:
 * GICv2 or GICv3, selected at boot). Interrupt IDs are the controller's INTIDs;
 * the board names them in plat/<board>/board.h.
 *
 * SGIs 0..15 are inter-processor interrupts: SGI 0 wakes an idle CPU to run
 * the scheduler, SGI 1 asks CPU 0 to reprogram its timer.
 */
namespace Intc {

/* Distributor and boot-CPU state. Call once, on the boot CPU. */
void init();
/* This CPU's banked interface (or redistributor). Call on every CPU. */
void init_cpu();
/* Route and unmask a shared or per-CPU interrupt. */
void enable_irq(uint32_t irq);
/* Mask a shared or per-CPU interrupt. */
void disable_irq(uint32_t irq);
/* Maximum number of CPUs addressable with directed IPIs. */
uint32_t ipi_cpu_limit();
/* Send SGI |sgi| to CPU |cpu|. */
void send_ipi(uint32_t cpu, uint32_t sgi);

/*
 * Claim the highest-priority pending interrupt. The token identifies it for
 * irq_of() and eoi(); its encoding is the controller's business.
 */
uint32_t acknowledge();
/* The interrupt ID carried by |token|. */
uint32_t irq_of(uint32_t token);
/* True when |irq| is a special value (no interrupt was pending). */
bool is_spurious(uint32_t irq);
/* Complete the interrupt identified by |token|. */
void eoi(uint32_t token);

}  // namespace Intc
