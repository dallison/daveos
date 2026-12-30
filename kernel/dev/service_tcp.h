#pragma once

#include "kresult.h"
#include "tcp_service.h"

#include <span>

class ServiceEndpoint;

#if DAVEOS_CONFIG_SVC_TCP
[[nodiscard]] bool service_tcp_active(const ServiceEndpoint& ep);
[[nodiscard]] KStatus service_tcp_start(ServiceEndpoint& ep);
[[nodiscard]] KStatus service_tcp_route(ServiceEndpoint& ep, DaveosTcpPacket& packet);
void service_tcp_drain(ServiceEndpoint& ep);

/* IP calls this with a complete segment in kernel memory, possibly from IRQ. */
void service_tcp_input(const DaveosTcpPacket& packet,
                       std::span<const uint8_t> segment);

/* IP route lookups for NET. Select a source when unspecified, otherwise
 * require local ownership. A local destination bypasses IP transmission. */
namespace Ipv4 {
[[nodiscard]] bool tcp_route(uint32_t dst, uint32_t& src, bool& local);
}
namespace Ipv6 {
[[nodiscard]] bool tcp_route(const uint8_t dst[16], uint8_t src[16], bool& local);
}
#else
inline bool service_tcp_active(const ServiceEndpoint&) { return false; }
#endif
