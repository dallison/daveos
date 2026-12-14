#pragma once

#include "kresult.h"

/*
 * CYW43455 (BCM4345/6) WiFi driver over SDIO backplane.
 *
 * Loads firmware from /lib/firmware/brcm/ via VFS after mount, registers
 * NetDevice "wlan0" with NetRegistry, and supports WPA2-PSK join via the
 * on-chip firmware supplicant (BCDC/SDPCM control path).
 */
namespace Cyw43455 {

/* Probe SDIO bus, download firmware if present, register wlan0.
 * Returns 0 on success, -1 on hard error.
 * May leave the interface unassociated if firmware is unavailable. */
int init();

/* Associate with a WPA2-PSK network. Blocking; returns kok() on success. */
KStatus join_wpa2(const char* ssid, const char* psk);

/* True when the chip reports associated to an AP. */
bool associated();

/* Called from the timer tick to drain RX and service events. */
void service(uint64_t now_ns);

}  // namespace Cyw43455
