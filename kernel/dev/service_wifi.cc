#include "dev/service_wifi.h"

#if DAVEOS_SERVICE_WIFI

#include "dev/service_peer.h"
#include "mutex.h"
#include "ns.h"
#include "sdio_bus.h"
#include "subspace/service_endpoint.h"
#include "thread.h"
#include "uaccess.h"

#include <memory>
#include <new>
#include <string.h>

namespace {

// The controller outlives any given driver. A replacement must probe before
// its first command, after all commands of the old generation have retired.
Mutex bus;
uint64_t owner;

KResult<int64_t> result(KStatus st) {
  if (!st) return kerr_t<int64_t>(st.error());
  return int64_t{0};
}

}  // namespace

KResult<int64_t> service_wifi_sdio(ServiceEndpoint& ep, uintptr_t arg) {
  if (!ep.is_nic() || !service_wifi_slot(ep.instance()) ||
      Ns::current_net() != Ns::init_net())
    return kerr_t<int64_t>(KError::Perm);
  PollWaitScope unwind;
  DaveosSdio io{};
  if (!UAccess::copyin(&io, arg, sizeof(io)))
    return kerr_t<int64_t>(KError::Fault);
  if (io.func > 2 || io.addr > 0x1ffff || (io.func == 2 && io.addr))
    return kerr_t<int64_t>(KError::Inval);

  // Never program DMA with an address from the request. Ordinary transfers
  // have a private staging buffer; copy faults cannot hold up a new owner.
  alignas(4) uint8_t small[64];  // Register access and the first F2 block.
  std::unique_ptr<uint8_t[]> large;
  uint8_t* scratch = small;
  if (io.op == DAVEOS_SDIO_READ53 || io.op == DAVEOS_SDIO_WRITE53) {
    if (!io.func || !io.len || io.block > 1 ||
        (io.block ? (io.len > DAVEOS_SDIO_MAX || io.len % 64) : io.len > 512))
      return kerr_t<int64_t>(KError::Inval);
    if (io.len > sizeof(small)) {
      large.reset(new (std::nothrow) uint8_t[io.len]);
      if (!large) return kerr_t<int64_t>(KError::Nomem);
      scratch = large.get();
    }
    if (io.op == DAVEOS_SDIO_WRITE53 &&
        !UAccess::copyin(scratch, io.data, io.len))
      return kerr_t<int64_t>(KError::Fault);
  }

  {
    MutexGuard guard(bus);
    if (ep.dead()) return kerr_t<int64_t>(KError::Io);
    if (io.op == DAVEOS_SDIO_PROBE) {
      owner = 0;
      if (SdioBus::probe() != 0) return kerr_t<int64_t>(KError::Nxio);
      owner = ep.generation();
      return int64_t{0};
    }
    if (owner != ep.generation()) return kerr_t<int64_t>(KError::Nxio);
    switch (io.op) {
      case DAVEOS_SDIO_READ52: {
        auto b = SdioBus::cmd52_read(io.func, io.addr);
        if (!b) return kerr_t<int64_t>(b.error());
        return static_cast<int64_t>(*b);
      }
      case DAVEOS_SDIO_WRITE52:
        if (io.value > 255) return kerr_t<int64_t>(KError::Inval);
        return result(SdioBus::cmd52_write(io.func, io.addr, io.value));
      case DAVEOS_SDIO_READ53:
        if (auto st = SdioBus::cmd53_read(io.func, io.addr, scratch,
                                          io.len, io.block); !st)
          return kerr_t<int64_t>(st.error());
        break;
      case DAVEOS_SDIO_WRITE53: {
        auto st = SdioBus::cmd53_write(io.func, io.addr, scratch, io.len, io.block);
        if (io.func == 2) explicit_bzero(scratch, io.len);
        return result(st);
      }
      case DAVEOS_SDIO_ENABLE:
        if (!io.func) return kerr_t<int64_t>(KError::Inval);
        return result(SdioBus::enable_function(io.func));
      case DAVEOS_SDIO_BLOCK_SIZE:
        if (!io.func || io.value != 64) return kerr_t<int64_t>(KError::Inval);
        return result(SdioBus::set_block_size(io.func, io.value));
      case DAVEOS_SDIO_DMA_ENABLED:
        return static_cast<int64_t>(SdioBus::dma_enabled());
      case DAVEOS_SDIO_SET_DMA:
        if (io.value > 1) return kerr_t<int64_t>(KError::Inval);
        SdioBus::set_dma_enabled(io.value);
        return int64_t{0};
      case DAVEOS_SDIO_RX_LEASE:
        return result(service_peer_wifi_receive(ep, io));
      default:
        return kerr_t<int64_t>(KError::Inval);
    }
  }
  if (!UAccess::copyout(io.data, scratch, io.len))
    return kerr_t<int64_t>(KError::Fault);
  return int64_t{0};
}
#endif
