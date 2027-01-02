#pragma once

#include "kresult.h"
#include "service_usb_abi.h"

class ServiceEndpoint;

/* The dispatcher checks USB_STORAGE and attachment. Only block announcement
 * and withdrawal are handled here; interface claims belong to usbd. */
[[nodiscard]] KResult<int64_t> service_usb_ioctl(ServiceEndpoint& ep,
                                                unsigned long req,
                                                uintptr_t arg);
