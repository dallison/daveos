#pragma once

#include "kresult.h"

class ServiceEndpoint;

// Open the deferred login gate. Only the endpoint's CLAIM touches hardware.
void service_xhci_start();
[[nodiscard]] KResult<int64_t> service_xhci_ioctl(ServiceEndpoint& ep,
                                                 unsigned long req,
                                                 uintptr_t arg);
// Called after marking the endpoint dead, before generic grant revocation.
void service_xhci_shutdown(ServiceEndpoint* ep);
