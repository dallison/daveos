#include "dev/service_transport.h"

#include "dev/service_peer.h"
#include "ipv4.h"
#include "ipv6.h"
#include "irqsave.h"
#include "ns.h"
#include "subspace/service_endpoint.h"
#include "thread.h"
#include "uaccess.h"

#include <cstring>

namespace {

using subspace::PrivateChannel;
DaveosNetLinks g_links{1, 0, DAVEOS_CONFIG_IPV6, {}};
uint64_t g_cookie;

DaveosNetLink* find_link(const char* name) {
  for (size_t i = 0; i < g_links.count; ++i)
    if (!std::strcmp(g_links.links[i].name, name)) return &g_links.links[i];
  return nullptr;
}

/* The kernel lock serializes CPUs. Mask local IRQs for the active endpoint
 * and ingress ring. No endpoint mutex, eventfd or allocation on the IRQ path:
 * even a nonblocking PrivateChannel publish takes the trigger's mutex. */
KRefPtr<ServiceEndpoint> g_netd;
uint64_t g_generation;
bool g_started;
Thread* g_waiter;
Mutex g_drain_lock;

struct Pending {
  DaveosNetFrame packet;
  uint64_t generation;
  size_t size;
  uint8_t data[DAVEOS_NET_FRAME_MAX];
};

/* Builtin/module NICs only. Never retain a device pointer across a yield. */
constexpr size_t kSlots = PrivateChannel::kSlots;
Pending g_pending[kSlots];
size_t g_head, g_count;

void publish_worker(void*) {
  for (;;) {
    KRefPtr<ServiceEndpoint> ep;
    {
      IrqSave irq;
      while (g_count == 0) {
        g_waiter = scheduler.current;
        scheduler.current->state = THREAD_WAITING;
        thread_block();
        g_waiter = nullptr;
      }
      if (g_pending[g_head].generation == g_generation) {
        ep = g_netd;
      }
    }
    /* Only this worker advances the head. Keep the bytes reserved and the
     * endpoint pinned through publication, including the eventfd wakeup. */
    const Pending& p = g_pending[g_head];
    if (ep && !ep->dead()) {
      (void)ep->tx_frames().publish(
          &p.packet, sizeof(p.packet),
          reinterpret_cast<uintptr_t>(p.data), p.size,
          /*tail_is_kernel=*/true);
    }
    {
      IrqSave irq;
      g_head = (g_head + 1) % kSlots;
      --g_count;
    }
  }
}

void shutdown_netd(ServiceEndpoint* ep) {
  service_peer_offline(*ep);
  IrqSave irq;
  if (g_netd.get() == ep) {
    /* shutdown() pins ep. Old queued segments carry no endpoint pointers
     * and the worker will discard them even after an immediate restart. */
    g_netd.reset();
    ++g_generation;
  }
}

}  // namespace

bool service_net_active(const ServiceEndpoint& ep) {
  IrqSave irq;
  return g_netd.get() == &ep && !ep.dead();
}

KStatus service_net_start(ServiceEndpoint& ep) {
  if (!ep.is_net() || Ns::current_net() != Ns::init_net()) {
    return kerr(KError::Perm);
  }
  MutexGuard guard(g_drain_lock);
  ep.set_driver_shutdown_hook(shutdown_netd);
  if (ep.dead()) return kerr(KError::Io);
  if (g_netd) return g_netd.get() == &ep ? kok() : kerr(KError::Busy);
  /* One kernel worker across all generations; no reference while idle. */
  if (!g_started) {
    void* stack = thread_alloc_kstack();
    if (!stack) return kerr(KError::Nomem);
    auto id = scheduler.create("netd-rx", publish_worker, nullptr, 9, stack,
                               THREAD_KSTACK_SIZE);
    if (!id) {
      thread_free_kstack(stack);
      return kerr(id.error());
    }
    g_started = true;
  }
  {
    IrqSave irq;
    if (ep.dead()) return kerr(KError::Io);
    g_netd = KRefPtr<ServiceEndpoint>::share(&ep);
  }
  service_peer_online(ep);
  return kok();
}

void Ipv4::input(NetDevice* dev, std::span<const uint8_t> data) {
  IrqSave irq;
  if (!dev || !g_netd || g_netd->dead() || data.size() > DAVEOS_NET_FRAME_MAX ||
      data.size() < 14 || g_count == kSlots) return;
  auto* link = find_link(dev->name());
  if (!link || link->nic_generation) return;
  Pending& frame = g_pending[(g_head + g_count) % kSlots];
  frame.packet.cookie = link->cookie;
  frame.generation = g_generation;
  frame.size = data.size();
  std::memcpy(frame.data, data.data(), data.size());
  dev->note_rx(data.size());
  ++g_count;
  if (g_waiter) {
    scheduler.wake(*g_waiter);
    g_waiter = nullptr;
  }
}

void service_net_drain(ServiceEndpoint& ep) {
  /* Syscall only. Serialize the single private scratch buffer even across a
   * device wakeup. Never parse a header or transmit from writable mappings. */
  static uint8_t bytes[DAVEOS_NET_FRAME_MAX];
  MutexGuard guard(g_drain_lock);
  auto& rx = ep.rx_frames();
  bool freed = false;
  for (int n = 0; n < PrivateChannel::kSlots && service_net_active(ep); ++n) {
    PrivateChannel::Message msg;
    const auto taken = rx.take(&msg);
    if (taken == PrivateChannel::Taken::Empty) break;
    freed = true;
    if (taken == PrivateChannel::Taken::Corrupt) continue;
    DaveosNetFrame packet;
    if (msg.size < sizeof(packet) + 14 ||
        msg.size > sizeof(packet) + sizeof(bytes)) {
      rx.release(msg);
      continue;
    }
    const size_t size = msg.size - sizeof(packet);
    std::memcpy(&packet, msg.data, sizeof(packet));
    std::memcpy(bytes, msg.data + sizeof(packet), size);
    rx.release(msg);
    for (size_t i = 0; i < g_links.count; ++i) {
      const auto& link = g_links.links[i];
      if (link.cookie != packet.cookie || link.nic_generation ||
          !std::strcmp(link.name, "lo")) continue;
      if (auto* dev = NetRegistry::find(link.name)) {
        dev->note_tx(size);
        (void)dev->transmit({bytes, size});
      }
      break;
    }
  }
  if (freed) rx.wake();
}

KStatus service_net_add(NetDevice& dev) {
  if (g_links.count == DAVEOS_NET_LINK_MAX || std::strlen(dev.name()) >= 16)
    return kerr(KError::Inval);
  DaveosNetLink link{};
  std::strcpy(link.name, dev.name());
  dev.mac(link.mac);
  IrqSave irq;
  link.cookie = ++g_cookie;
  for (size_t i = g_links.count; i; --i) g_links.links[i] = g_links.links[i - 1];
  g_links.links[0] = link;
  ++g_links.count;
  ++g_links.revision;
  return kok();
}

void service_net_remove(NetDevice& dev) {
  IrqSave irq;
  for (size_t i = 0; i < g_links.count; ++i) {
    if (std::strcmp(g_links.links[i].name, dev.name())) continue;
    --g_links.count;
    for (; i < g_links.count; ++i) g_links.links[i] = g_links.links[i + 1];
    g_links.links[i] = {};
    ++g_links.revision;
    return;
  }
}

void service_net_direct(const char* name, uint64_t generation) {
  if (auto* link = find_link(name)) {
    link->nic_generation = generation;
    ++g_links.revision;
  }
}

KStatus service_net_links(ServiceEndpoint& ep, uintptr_t arg) {
  uint64_t revision;
  if (!UAccess::copyin(&revision, arg, sizeof(revision))) return kerr(KError::Fault);
  if (!service_net_active(ep)) return kerr(KError::Io);
  if (revision == g_links.revision) return kok();
  const auto snapshot = g_links;
  return UAccess::copyout(arg, &snapshot, sizeof(snapshot)) ? kok() : kerr(KError::Fault);
}

KStatus service_net_save(ServiceEndpoint& ep, const DaveosNetLink& link) {
  if (!service_net_active(ep)) return kerr(KError::Io);
  if (link.name[15] || link.config.prefix > 128) return kerr(KError::Inval);
  auto* current = find_link(link.name);
  if (!current || current->cookie != link.cookie) return kerr(KError::NotFound);
  current->config = link.config;
  ++g_links.revision;
  return kok();
}

KStatus service_net_account(ServiceEndpoint& ep, const DaveosNetCounts& counts) {
  if (!service_net_active(ep)) return kerr(KError::Io);
  for (size_t i = 0; i < g_links.count; ++i) {
    const auto& link = g_links.links[i];
    if (link.cookie != counts.cookie) continue;
    if (auto* dev = NetRegistry::find(link.name)) {
      dev->note_rx(counts.rx_bytes, counts.rx_packets);
      dev->note_tx(counts.tx_bytes, counts.tx_packets);
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

/* Boot config and the pre-userspace rtnetlink self-check seed the mirror.
 * After startup only netd can commit new settings to the mirror. */
static KStatus configure(uint32_t op, const DaveosNetLink& row) {
  if (!g_started) {
    auto* link = find_link(row.name);
    if (!link) return kerr(KError::NotFound);
    link->config = row.config;
    ++g_links.revision;
    return kok();
  }
  return service_net_control(op, &row, sizeof(row));
}

KStatus Ipv4::set_ifconfig(const char* name, const IfConfig& cfg, Update update) {
  auto* link = find_link(name);
  if (!link) return kerr(KError::NotFound);
  auto row = *link;
  row.config.addr = cfg.addr;
  row.config.mask = cfg.netmask;
  row.config.gateway = cfg.gateway;
  const auto op = update == Update::Address ? DAVEOS_NET_ADDRESS4
                : update == Update::Gateway ? DAVEOS_NET_GATEWAY4 : DAVEOS_NET_SET4;
  return configure(op, row);
}

KStatus Ipv4::get_ifconfig(const char* name, IfConfig* cfg) {
  auto* link = find_link(name);
  if (!link) return kerr(KError::NotFound);
  const auto& c = link->config;
  *cfg = {c.addr, c.mask, c.gateway, c.addr != 0};
  return kok();
}

KStatus Ipv4::ping(uint32_t dst, uint32_t timeout) {
  return service_net_control(DAVEOS_NET_PING4, &dst, sizeof(dst), timeout);
}

#if DAVEOS_CONFIG_IPV6
KStatus Ipv6::configure_loopback() { return kok(); }  // Initialized by netd.

KStatus Ipv6::get_ifconfig(const char* name, IfConfig* cfg) {
  auto* link = find_link(name);
  if (!link) return kerr(KError::NotFound);
  const auto& c = link->config;
  std::memcpy(cfg->addr, c.addr6, 16);
  std::memcpy(cfg->gateway, c.gateway6, 16);
  cfg->prefix_len = c.prefix;
  cfg->configured = c.prefix != 0;
  cfg->has_gateway = false;
  for (auto b : c.gateway6) if (b) cfg->has_gateway = true;
  return kok();
}

KStatus Ipv6::set_ifconfig(const char* name, const IfConfig& cfg) {
  auto* link = find_link(name);
  if (!link) return kerr(KError::NotFound);
  auto row = *link;
  std::memcpy(row.config.addr6, cfg.addr, 16);
  std::memcpy(row.config.gateway6, cfg.gateway, 16);
  row.config.prefix = cfg.prefix_len;
  return configure(DAVEOS_NET_SET6, row);
}

KStatus Ipv6::ping(const uint8_t dst[16], uint32_t timeout) {
  return service_net_control(DAVEOS_NET_PING6, dst, 16, timeout);
}
#endif
