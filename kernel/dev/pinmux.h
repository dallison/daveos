#pragma once

/*
 * GPIO pinmux ownership registry (Phase C).
 *
 * One mask of GPIO pins (bit N = line N) that must not be driven as plain
 * GPIO: pins the board wires to a kernel-owned peripheral (Pi 4 UART0 on
 * GPIO 14/15) plus pins claimed by whoever owns a bus that needs them
 * (i2c.ko claims GPIO 2/3, spi.ko claims GPIO 7-11). Userspace GPIO
 * drivers read the mask through DAVEOS_SERVICE_IOC_PINMUX_INFO and refuse
 * to touch reserved pins; claims are first-come, overlapping claims fail
 * with Busy. Always built into the kernel (unlike the service grants) so
 * loadable modules and built-in drivers coordinate through the same mask.
 */

#include "kresult.h"

#include <stdint.h>

/* Board-reserved pins plus all live claims. */
[[nodiscard]] uint64_t hw_pinmux_reserved();
/* Claim pins for a bus. Busy if any pin is already reserved or claimed. */
[[nodiscard]] KStatus hw_pinmux_claim(uint64_t mask);
/* Drop a previous claim. */
void hw_pinmux_release(uint64_t mask);
