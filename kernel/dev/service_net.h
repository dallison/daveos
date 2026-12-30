#pragma once

#include "inet_socket.h"
#include "kresult.h"
#include "service_protocol.h"

#include <cstdint>
#include <memory>

class ServiceEndpoint;

#if DAVEOS_CONFIG_SERVICES
/* Create a userspace-backed AF_INET/AF_INET6 socket if the "net" service is
 * bound and has a live endpoint. Returns NotFound when no net service is
 * active so FdTable falls back to the in-kernel stack. */
[[nodiscard]] KResult<std::unique_ptr<InetSocketBackend>> service_net_socket(
    int domain, int type, int protocol);

/* Phase D2: register/teardown and descriptor programming for NIC-class
 * ("netnic") endpoints, plus the timer-driven RX drain. Implemented in
 * dev/service_net_device.cc. */
[[nodiscard]] KStatus service_nic_announce(
    ServiceEndpoint& ep, const DaveosServiceNicAnnounce& req);
[[nodiscard]] KStatus service_nic_dma_addr(
    ServiceEndpoint& ep, const DaveosServiceNicDmaAddr& req);
void service_nic_service(uint64_t now_ns);
/* HwGrantManifest::quiesce for the NIC class. */
[[nodiscard]] bool service_nic_quiesce(uint32_t written);
#endif
