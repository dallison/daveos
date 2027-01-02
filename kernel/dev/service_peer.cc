#include "dev/service_peer.h"

#if DAVEOS_CONFIG_SERVICES

#include "dev/service_wifi.h"
#include "irqsave.h"
#include "ns.h"
#include "process.h"
#include "sdio_bus.h"
#include "subspace/service_endpoint.h"
#include "thread.h"
#include "uaccess.h"

#include <atomic>
#include <new>
#include <utility>

namespace {

using subspace::PrivateChannel;

/* Only the two processes touch the slot protocol. The kernel keeps the
 * anonymous files alive until either generation goes away. */
struct Pair {
  PrivateChannel to_net;
  PrivateChannel to_nic;
  std::atomic<int> refs{1};

  void ref() { refs.fetch_add(1, std::memory_order_relaxed); }
  void put() {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
  }
};

/* Like the NET registry, serialized by the kernel lock plus local IRQ
 * masking. Never allocate, fault on user memory or wake under the mask. */
KRefPtr<ServiceEndpoint> g_net;
struct Peer {
  KRefPtr<ServiceEndpoint> nic;
  KRefPtr<Pair> pair;

  bool live() const {
    return g_net && nic && !g_net->dead() && !nic->dead();
  }
};
Peer g_peers[DAVEOS_NETNIC_MAX];

void set_endpoint(ServiceEndpoint& ep, bool online) {
  if (!ep.is_net() && !ep.is_nic()) return;
  KRefPtr<ServiceEndpoint> old;
  KRefPtr<Pair> retired[DAVEOS_NETNIC_MAX];
  {
    IrqSave irq;
    auto& current = ep.is_net() ? g_net : g_peers[ep.instance()].nic;
    if (online) {
      if (ep.dead() || current.get() == &ep) return;
    } else if (current.get() != &ep) {
      return;
    }
    old = std::move(current);
    for (size_t i = 0; i < DAVEOS_NETNIC_MAX; ++i) {
      if (ep.is_net() || i == ep.instance())
        retired[i] = std::move(g_peers[i].pair);
    }
    if (online) current = KRefPtr<ServiceEndpoint>::share(&ep);
  }
  for (auto& pair : retired) {
    if (!pair) continue;
    pair->to_net.wake();
    pair->to_nic.wake();
  }
}

/* Called under IrqSave. The returned slot is permanent, its contents are
 * not. A stale NET_LINKS snapshot must never select a replacement NIC. */
Peer* select_peer(ServiceEndpoint& ep, uint64_t generation) {
  if (ep.is_nic()) {
    auto& peer = g_peers[ep.instance()];
    return peer.nic.get() == &ep ? &peer : nullptr;
  }
  if (g_net.get() != &ep) return nullptr;
  for (auto& peer : g_peers) {
    if (peer.nic && peer.nic->generation() == generation) return &peer;
  }
  return nullptr;
}

}  // namespace

void service_peer_online(ServiceEndpoint& ep) { set_endpoint(ep, true); }
void service_peer_offline(ServiceEndpoint& ep) { set_endpoint(ep, false); }

#if DAVEOS_SERVICE_WIFI
KStatus service_peer_wifi_receive(ServiceEndpoint& ep, const DaveosSdio& io) {
  static_assert(DAVEOS_NIC_SLOT_SIZE == 2048);
  KRefPtr<Pair> pair;
  {
    IrqSave irq;
    const auto& peer = g_peers[DAVEOS_WIFI_INSTANCE];
    if (peer.nic.get() != &ep || !peer.live() || !peer.pair ||
        io.net_generation != g_net->generation())
      return kerr(KError::Again);
    pair = peer.pair;
  }
  auto* base = pair->to_net.publisher_payload(io.slot);
  if (!base) return kerr(KError::Again);
  bool quarantine = false;
  auto st = SdioBus::read_lease(base, io.offset, io.len, quarantine);
  if (quarantine) {
    // Hardware may still own these pages. The bus permanently disables DMA,
    // so there can be at most one such pair for the lifetime of this boot.
    pair->ref();
    ep.shutdown();
    return kerr(KError::Io);
  }
  return st;
}
#endif

KResult<int64_t> service_peer_attach(ServiceEndpoint& ep, uintptr_t arg) {
  if (!ep.is_net() && !ep.is_nic()) return kerr_t<int64_t>(KError::Inval);
  if (Ns::current_net() != Ns::init_net()) return kerr_t<int64_t>(KError::Perm);

  PollWaitScope unwind;
  DaveosNetPeer out{};
  if (!UAccess::copyin(&out, arg, sizeof(out))) return kerr_t<int64_t>(KError::Fault);
  KRefPtr<Pair> pair;
  Peer* peer;
  uintptr_t prefer_below = 0;
  {
    IrqSave irq;
    if (ep.dead()) return kerr_t<int64_t>(KError::Io);
    peer = select_peer(ep, out.nic_generation);
    if (!peer || !peer->live()) return kerr_t<int64_t>(KError::Again);
    if (peer->pair && out.net_generation == g_net->generation() &&
        out.nic_generation == peer->nic->generation())
      return int64_t{0};
    out.net_generation = g_net->generation();
    out.nic_generation = peer->nic->generation();
    if (service_wifi_slot(peer->nic->instance())) prefer_below = 1u << 30;
    pair = peer->pair;
  }
  if (!pair) {
    auto fresh = KRefPtr<Pair>::adopt(new (std::nothrow) Pair);
    if (!fresh) return kerr_t<int64_t>(KError::Nomem);
    if (auto st = fresh->to_net.create("peer.net", DAVEOS_NIC_SLOT_SIZE,
                                       prefer_below); !st)
      return kerr_t<int64_t>(st.error());
    if (auto st = fresh->to_nic.create("peer.nic", DAVEOS_NIC_SLOT_SIZE); !st)
      return kerr_t<int64_t>(st.error());
    fresh->to_net.trigger()->set_status_flags(VFS_O_NONBLOCK);
    fresh->to_nic.trigger()->set_status_flags(VFS_O_NONBLOCK);
    /* Allocation can sleep. Both endpoints may have tried to create the
     * pair, or one may have restarted. Generations are never reused. */
    IrqSave irq;
    if (!peer->live() || out.net_generation != g_net->generation() ||
        out.nic_generation != peer->nic->generation())
      return kerr_t<int64_t>(KError::Again);
    if (!peer->pair) peer->pair = std::move(fresh);
    pair = peer->pair;
  }

  auto& table = Process::current->fds;
  struct Installed {
    int fd;
    File* file;  // pinned by pair through copyout and rollback
  } installed[6];
  size_t count = 0;
  KError error = KError::Ok;
  auto share = [&](const KRefPtr<File>& file) -> int32_t {
    if (error != KError::Ok) return -1;
    auto fd = table.share_file(file.get(), /*cloexec=*/true);
    if (!fd) {
      error = fd.error();
      return -1;
    }
    installed[count++] = Installed{*fd, file.get()};
    return *fd;
  };
  auto describe = [&](const PrivateChannel& ch) {
    return DaveosServiceChannel{
        share(ch.control_file()), share(ch.buffer_file()), share(ch.trigger()),
        PrivateChannel::kSlots, static_cast<int32_t>(ch.slot_size()),
        PrivateChannel::kUserId};
  };
  out.rx = describe(ep.is_net() ? pair->to_net : pair->to_nic);
  out.tx = describe(ep.is_net() ? pair->to_nic : pair->to_net);
  if (error == KError::Ok && !UAccess::copyout(arg, &out, sizeof(out)))
    error = KError::Fault;
  if (error == KError::Ok) {
    IrqSave irq;
    if (peer->live() && peer->pair == pair) return int64_t{1};
    error = KError::Again;
  }
  while (count > 0) {
    const auto& entry = installed[--count];
    if (table.file(entry.fd) == entry.file) (void)table.close(entry.fd);
  }
  return kerr_t<int64_t>(error);
}

#endif
