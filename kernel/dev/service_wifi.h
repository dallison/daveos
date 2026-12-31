#pragma once

#include "board.h"
#include "kresult.h"
#include "wifi_service.h"

class ServiceEndpoint;

#if defined(DAVEOS_BOARD_RPI4) && DAVEOS_CONFIG_SERVICES && DAVEOS_CONFIG_WIFI
#define DAVEOS_SERVICE_WIFI 1
KResult<int64_t> service_wifi_sdio(ServiceEndpoint& ep, uintptr_t arg);
KStatus service_wifi_join(const DaveosWifiJoin& args);
#else
#define DAVEOS_SERVICE_WIFI 0
#endif

inline constexpr bool service_wifi_slot(uint32_t instance) {
  return DAVEOS_SERVICE_WIFI && instance == DAVEOS_WIFI_INSTANCE;
}
