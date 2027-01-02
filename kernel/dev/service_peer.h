#pragma once

#include "kresult.h"
#include "net_peer_abi.h"

#include <cstdint>

class ServiceEndpoint;

/* Register only after NET_START or NIC_ANNOUNCE succeeds. Shutdown of an
 * older endpoint must not tear down the current pair. */
void service_peer_online(ServiceEndpoint& ep);
void service_peer_offline(ServiceEndpoint& ep);
[[nodiscard]] KResult<int64_t> service_peer_attach(ServiceEndpoint& ep,
                                                  uintptr_t arg);

struct DaveosSdio;
/* Called with the SDIO bus serialized. Pins the exact peer until completion. */
[[nodiscard]] KStatus service_peer_wifi_receive(ServiceEndpoint& ep,
                                               const DaveosSdio& io);
