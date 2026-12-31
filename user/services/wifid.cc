/* Pi 4 NETNIC instance 1. Only this loop enters the CYW driver, including
 * during a blocking join. The kernel owns the SDIO host and all DMA. */
#include "cyw43455.h"
#include "net_peer.h"
#include "nic_hw.h"
#include "sdio_bus.h"
#include "service.h"
#include "wifi_service.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

netd::NetPeer& wifi_peer() {
  static netd::NetPeer peer;
  return peer;
}

int wifi_endpoint_fd() { return daveos::service::kEndpointFd; }

void wifi_receive(const uint8_t* frame, uint16_t length) {
  (void)wifi_peer().send(frame, length);
}

namespace SdioBus {
namespace {

// DaveOS syscall returns -errno directly. Never retry an F2 transfer: the
// FIFO may have advanced even when the controller reported an error.
long command(DaveosSdioOp op, uint8_t func = 0, uint32_t addr = 0,
             uint32_t value = 0, const void* data = nullptr, uint32_t len = 0,
             bool block = false) {
  DaveosSdio io{};
  io.op = op;
  io.func = func;
  io.addr = addr;
  io.value = value;
  io.data = reinterpret_cast<uintptr_t>(data);
  io.len = len;
  io.block = block;
  return syscall(SYS_ioctl, wifi_endpoint_fd(),
                 static_cast<long>(DAVEOS_SERVICE_IOC_SDIO), &io);
}

KStatus status(long rc) {
  if (rc == 0) return kok();
  if (rc == -EINVAL) return kerr(KError::Inval);
  if (rc == -ENXIO) return kerr(KError::Nxio);
  if (rc == -ETIMEDOUT) return kerr(KError::TimedOut);
  return kerr(KError::Io);
}

}  // namespace

int probe() { return command(DAVEOS_SDIO_PROBE) == 0 ? 0 : -1; }

KResult<uint8_t> cmd52_read(uint8_t func, uint32_t addr) {
  const long rc = command(DAVEOS_SDIO_READ52, func, addr);
  if (rc < 0 || rc > 255) return kerr_t<uint8_t>(status(rc).error());
  return static_cast<uint8_t>(rc);
}

KStatus cmd52_write(uint8_t func, uint32_t addr, uint8_t value) {
  return status(command(DAVEOS_SDIO_WRITE52, func, addr, value));
}

KStatus cmd53_read(uint8_t func, uint32_t addr, void* buf, uint32_t len,
                   bool block) {
  return status(command(DAVEOS_SDIO_READ53, func, addr, 0, buf, len, block));
}

KStatus cmd53_write(uint8_t func, uint32_t addr, const void* buf, uint32_t len,
                    bool block) {
  return status(command(DAVEOS_SDIO_WRITE53, func, addr, 0, buf, len, block));
}

KStatus enable_function(uint8_t func) {
  return status(command(DAVEOS_SDIO_ENABLE, func));
}

KStatus set_block_size(uint8_t func, uint16_t size) {
  return status(command(DAVEOS_SDIO_BLOCK_SIZE, func, 0, size));
}

bool dma_enabled() { return command(DAVEOS_SDIO_DMA_ENABLED) == 1; }

void set_dma_enabled(bool on) {
  (void)command(DAVEOS_SDIO_SET_DMA, 0, 0, on);
}

}  // namespace SdioBus

namespace {
using daveos::service::Endpoint;
using daveos::service::Request;

int join(Endpoint& ep, const Request& req) {
  DaveosWifiJoin args{};
  const size_t len = req.payload_size();
  const bool valid = req.body_case() == Request::kDriverIoFieldNumber &&
                     req.driver_io().op() == DAVEOS_WIFI_JOIN &&
                     len == sizeof(args) && len <= ep.payload_max();
  if (valid) memcpy(&args, ep.payload(), sizeof(args));
  // The private request slot is mapped read/write and held until try_next().
  // Erase it before the potentially long association, even for bad requests.
  if (len) {
    explicit_bzero(const_cast<uint8_t*>(ep.payload()),
                   len < ep.payload_max() ? len : ep.payload_max());
  }
  int rc = -EINVAL;
  if (valid && args.ssid[0] && memchr(args.ssid, 0, sizeof(args.ssid)) &&
      memchr(args.psk, 0, sizeof(args.psk)) && strlen(args.psk) >= 8) {
    rc = static_cast<int>(
        kstatus_to_errno(Cyw43455::join_wpa2(args.ssid, args.psk)));
  }
  explicit_bzero(&args, sizeof(args));
  return rc;
}

void run(Endpoint& ep, bool online) {
  auto& peer = wifi_peer();
  bool notice = false;
  for (;;) {
    const Request* req = ep.try_next();
    if (notice && !ep.ring()) return;  // Return one-way notice slots.
    notice = false;
    if (req) {
      if (req->body_case() == Request::kCancelFieldNumber ||
          req->body_case() == Request::kReleaseFieldNumber) {
        notice = true;
      } else if (!ep.reply(*req, join(ep, *req))) {
        return;
      }
    }

    if (online) {
      peer.refresh(ep.fd());
      Cyw43455::service();
      // Bound TX so a busy NET peer cannot starve control requests or RX.
      uint8_t frame[DAVEOS_NIC_SLOT_SIZE];
      for (unsigned i = 0; i < 16; ++i) {
        size_t length;
        if (!peer.receive(frame, length)) break;
        if (Cyw43455::associated()) {
          (void)Cyw43455::transmit({frame, length});
        }
      }
    }

    // A trigger counts wakes, not requests. Recheck both queues after every
    // wake; NetPeer::receive drains the peer counter itself.
    pollfd fds[] = {{ep.raw_requests().poll_fd, POLLIN, 0},
                    {ep.fd(), 0, 0},
                    {peer.trigger(), POLLIN, 0}};
    if (poll(fds, 3, req ? 0 : online ? 10 : -1) < 0) {
      if (errno == EINTR) continue;
      return;
    }
    constexpr short errors = POLLERR | POLLHUP | POLLNVAL;
    if ((fds[0].revents | fds[1].revents) & errors) return;
    if (fds[2].revents & errors) peer.disconnect();
    if (fds[0].revents & POLLIN) {
      uint64_t count;
      if (read(fds[0].fd, &count, sizeof(count)) < 0 && errno != EINTR) return;
    }
  }
}
}  // namespace

int main() {
  Endpoint ep(wifi_endpoint_fd());
  if (!ep.ok() || ep.is_pipe() || ep.instance() != DAVEOS_WIFI_INSTANCE) {
    fprintf(stderr, "wifid: no usable WiFi endpoint\n");
    return 1;
  }
  const bool online = Cyw43455::init() == 0 && Cyw43455::mac() != nullptr;
  if (online && !daveos::service::nic::announce(
                    ep.fd(), DAVEOS_NIC_KIND_CYW43455, "wlan0", Cyw43455::mac())) {
    fprintf(stderr, "wifid: wlan0 announce failed\n");
    return 1;
  }
  // Missing firmware is not a reason to stall boot or restart in a loop.
  // Keep servicing the endpoint (join returns ENXIO) without advertising a NIC.
  if (!online) fprintf(stderr, "wifid: wlan0 unavailable\n");
  daveos::service::notify_ready();
  run(ep, online);
  return 0;
}
