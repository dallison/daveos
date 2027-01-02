#pragma once

#include "kresult.h"
#include "net_service.h"

#include <span>

class ServiceEndpoint;
class NetDevice;

[[nodiscard]] bool service_net_active(const ServiceEndpoint& ep);
[[nodiscard]] KStatus service_net_start(ServiceEndpoint& ep);
void service_net_drain(ServiceEndpoint& ep);
[[nodiscard]] KStatus service_net_links(ServiceEndpoint& ep, uintptr_t arg);
[[nodiscard]] KStatus service_net_save(ServiceEndpoint& ep, const DaveosNetLink& link);
[[nodiscard]] KStatus service_net_account(ServiceEndpoint& ep, const DaveosNetCounts& counts);
[[nodiscard]] KStatus service_net_control(uint32_t op, const void* data,
                                         size_t size, uint32_t timeout = 0);

/* Registered in the same order as NetRegistry (also the AF_PACKET index). */
[[nodiscard]] KStatus service_net_add(NetDevice& dev);
void service_net_remove(NetDevice& dev);
void service_net_direct(const char* name, uint64_t generation);
