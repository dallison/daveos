#pragma once

#include "kresult.h"
#include "service_ramfb_abi.h"

class ServiceEndpoint;

/* Called only for the RAMFB class's driver descriptor. */
[[nodiscard]] KResult<int64_t> service_ramfb_ioctl(ServiceEndpoint& ep,
                                                   unsigned long req,
                                                   uintptr_t arg);
