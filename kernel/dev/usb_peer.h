#pragma once

#include "kresult.h"
#include "usb_peer_abi.h"

class ServiceEndpoint;

namespace UsbPeer {
constexpr bool member(uint32_t cls) {
  return cls == DAVEOS_SERVICE_CLASS_USB_XHCI || cls == DAVEOS_SERVICE_CLASS_USB_BUS ||
         cls == DAVEOS_SERVICE_CLASS_USB_HID || cls == DAVEOS_SERVICE_CLASS_USB_STORAGE;
}
void online(ServiceEndpoint& ep);
void offline(ServiceEndpoint& ep);
KResult<int64_t> attach(ServiceEndpoint& ep, uintptr_t arg);
}  // namespace UsbPeer
