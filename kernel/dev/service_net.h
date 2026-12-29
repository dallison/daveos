#pragma once

#include "inet_socket.h"
#include "kresult.h"

#include <memory>

#if DAVEOS_CONFIG_KERNEL_SERVICES
/* Create a userspace-backed AF_INET/AF_INET6 socket if the "net" service is
 * bound and has a live endpoint. Returns NotFound when no net service is
 * active so FdTable falls back to the in-kernel stack. */
[[nodiscard]] KResult<std::unique_ptr<InetSocketBackend>> service_net_socket(
    int domain, int type, int protocol);
#endif
