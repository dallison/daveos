// Run only on the disposable test image with Flight's USB graph stopped.
#include "service.h"
#include "usb_peer_abi.h"
#include "xhci_grant.h"

#include <cstdio>

namespace svc = daveos::service;

int main() {
  const uint32_t classes[] = {DAVEOS_SERVICE_CLASS_USB_BUS,
                              DAVEOS_SERVICE_CLASS_USB_HID,
                              DAVEOS_SERVICE_CLASS_USB_STORAGE};
  for (auto cls : classes) {
    const int binding = svc::bind(cls);
    if (binding < 0) return 1;
    const int fd = svc::make_endpoint(binding);
    svc::Endpoint endpoint(fd);
    if (!endpoint.ok()) return 2;
    DaveosXhciClaim claim{};
    DaveosXhciDma dma{};
    dma.pages = 1;
    DaveosUsbPeer peer{};
    peer.target = cls == DAVEOS_SERVICE_CLASS_USB_BUS
                      ? DAVEOS_SERVICE_CLASS_USB_BUS : DAVEOS_SERVICE_CLASS_USB_XHCI;
    if (syscall(SYS_ioctl, fd, long(DAVEOS_SERVICE_IOC_XHCI_CLAIM), &claim) != -EPERM ||
        syscall(SYS_ioctl, fd, long(DAVEOS_SERVICE_IOC_XHCI_DMA), &dma) != -EPERM ||
        syscall(SYS_ioctl, fd, long(DAVEOS_SERVICE_IOC_USB_PEER), &peer) != -EPERM)
      return 3;
    close(fd);
    close(binding);
  }
  std::puts("USB-GRANTS-DENIED");
  return 0;
}
