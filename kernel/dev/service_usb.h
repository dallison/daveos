#pragma once

#include "kresult.h"
#include "service_usb_abi.h"

class ServiceEndpoint;

/* The endpoint ioctl dispatcher must check the USB_STORAGE class first. */
[[nodiscard]] KResult<int64_t> service_usb_ioctl(ServiceEndpoint& ep,
                                                unsigned long req,
                                                uintptr_t arg);
