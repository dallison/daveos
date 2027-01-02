#pragma once

#include "kresult.h"

#include <stdint.h>

/*
 * SDIO host driver for the BCM2711 mmcnr controller (CYW43455 WiFi).
 *
 * Uses the same 32-bit-only SDHCI register model as sdhci.cc: 8/16-bit
 * accesses are synthesized via read-modify-write of the 32-bit word.
 * GPIO34-39 are configured as ALT3 (SDIO function 7) during probe.
 *
 * The bus provides CMD52 (single-byte) and CMD53 (byte/block) transfers
 * on SDIO functions 0/1/2 for the CYW43455 backplane. Block-mode CMD53s of
 * 256 bytes or more use the system DMA engine when a channel is available,
 * and PIO otherwise. Either way the call returns once the data has moved.
 */
namespace SdioBus {

/* Probe the mmcnr SDHCI controller, enumerate the SDIO device, and
 * switch to 4-bit @ 25 MHz. Returns 0 on success. */
int probe();

/* CMD52: single-byte read/write to function |func| register |addr|. */
KResult<uint8_t> cmd52_read(uint8_t func, uint32_t addr);
KStatus cmd52_write(uint8_t func, uint32_t addr, uint8_t val);

/* CMD53: multi-byte read/write (incrementing address).
 * |block| true ⇒ block mode (len = block count × block size).
 * |block| false ⇒ byte mode (len ≤ 512). */
KStatus cmd53_read(uint8_t func, uint32_t addr, void* buf, uint32_t len,
                   bool block);
KStatus cmd53_write(uint8_t func, uint32_t addr, const void* buf,
                    uint32_t len, bool block);

/* DMA from the F2 FIFO directly into an exclusively pinned 2048-byte slot.
 * The slot owns whole 64-byte cache lines; write the prefix only on success.
 * Offset must be word-aligned, len >= 256 and a multiple of 64. Only Again
 * permits fallback (no CMD53 issued). If quarantine is set, keep the slot
 * pinned and inaccessible until reboot: DMA may still be writing to it. */
KStatus read_lease(void* slot_base, uint32_t offset, uint32_t len,
                   bool& quarantine);

/* Whether large transfers use DMA. The bus turns it off by itself if the
 * engine stalls. Turning it on has no effect without a channel. */
bool dma_enabled();
void set_dma_enabled(bool on);

/* Enable SDIO function |func| via CCCR I/O Enable and wait for ready. */
KStatus enable_function(uint8_t func);

/* Set the block size for |func| in CCCR FBR. */
KStatus set_block_size(uint8_t func, uint16_t size);

}  // namespace SdioBus
