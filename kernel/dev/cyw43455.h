#pragma once

#include "kresult.h"

#if defined(DAVEOS_WIFID)
#include <span>

namespace netd {
class NetPeer;
}

// wifid owns the endpoint and the Ethernet peer. A false fast-path result
// leaves the F2 tail untouched for the driver's ordinary scratch read.
netd::NetPeer& wifi_peer();
int wifi_endpoint_fd();
bool wifi_try_receive(const uint8_t* first, uint16_t length, KStatus& status);
void wifi_receive(const uint8_t* frame, uint16_t length);
#endif

/*
 * CYW43455 (BCM4345/6) WiFi driver over SDIO backplane.
 *
 * Loads firmware from /lib/firmware/brcm/ after mount and runs the host
 * WPA2-PSK supplicant. The recovery kernel registers wlan0 directly;
 * wifid announces it to the network service once firmware is ready.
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

#if defined(DAVEOS_WIFID)
/* Only the wifid event loop may enter the driver. mac() is null without
 * firmware; in that case the service still answers join requests. */
const uint8_t* mac();
KStatus transmit(std::span<const uint8_t> frame);
void service();
#else
/* Called from the timer tick to drain RX and service events. */
void service(uint64_t now_ns);
#endif

}  // namespace Cyw43455
