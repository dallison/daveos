#include "cyw43455.h"
#include "net_peer.h"
#include "wifi_rx.h"

#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

bool wifi_try_receive(const uint8_t* first, uint16_t length, KStatus& status) {
  auto result = wifi::receive(wifi_peer(), first, length, [](DaveosSdio& io) {
    return syscall(SYS_ioctl, wifi_endpoint_fd(),
                   static_cast<long>(DAVEOS_SERVICE_IOC_SDIO), &io);
  });
  if (result == wifi::Rx::Fatal) {
    // Exit without running destructors that could return the lease.
    _exit(1);
  }
  static bool reported;
  if (result == wifi::Rx::Consumed && !reported) {
    reported = true;
    fprintf(stderr, "wifid: first SDIO RX DMA into Subspace lease completed\n");
  }
  status = result == wifi::Rx::Dropped ? kerr(KError::Fault) : kok();
  return !wifi::needs_scratch(result);
}
