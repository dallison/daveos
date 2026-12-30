#include "dev/service_tcp.h"

#if DAVEOS_CONFIG_SVC_TCP

#include "inet.h"
#include "ipv4.h"
#include "ipv6.h"
#include "irqsave.h"
#include "ns.h"
#include "subspace/service_endpoint.h"
#include "thread.h"

#include <cstring>

namespace {

using subspace::PrivateChannel;
static_assert(sizeof(DaveosTcpPacket) == 44);
constexpr uint8_t kTcp = 6;
constexpr size_t kMaxSegment = 65535;

/* The kernel lock serializes CPUs. Mask local IRQs for the active endpoint
 * and ingress ring. No endpoint mutex, eventfd or allocation on the IRQ path:
 * even a nonblocking PrivateChannel publish takes the trigger's mutex. */
KRefPtr<ServiceEndpoint> g_netd;
uint64_t g_generation;
bool g_started;
Thread* g_waiter;
Mutex g_drain_lock;

struct Pending {
  DaveosTcpPacket packet;
  uint64_t generation;
  size_t size;
};

/* Bound both messages and bytes. Extra space at the end lets a segment
 * crossing the ring boundary stay contiguous, including a full IPv6 payload. */
constexpr size_t kSlots = PrivateChannel::kSlots;
constexpr size_t kBudget = 128 * 1024;
Pending g_pending[kSlots];
uint8_t g_bytes[kBudget + kMaxSegment];
size_t g_head, g_count, g_offset, g_used;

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
          reinterpret_cast<uintptr_t>(g_bytes + g_offset), p.size,
          /*tail_is_kernel=*/true);
    }
    {
      IrqSave irq;
      g_offset = (g_offset + p.size) % kBudget;
      g_used -= p.size;
      g_head = (g_head + 1) % kSlots;
      --g_count;
    }
  }
}

void shutdown_netd(ServiceEndpoint* ep) {
  IrqSave irq;
  if (g_netd.get() == ep) {
    /* shutdown() pins ep. Old queued segments carry no endpoint pointers
     * and the worker will discard them even after an immediate restart. */
    g_netd.reset();
    ++g_generation;
  }
}

bool valid_segment(const DaveosTcpPacket& p, std::span<const uint8_t> data) {
  if (data.size() < 20 || data.size() > kMaxSegment) return false;
  const size_t header = (data[12] >> 4) * 4u;
  if (header < 20 || header > data.size()) return false;
  if (p.family == DAVEOS_AF_INET) {
    return data.size() <= kMaxSegment - 20 && p.src != 0;
  }
  return p.family == DAVEOS_AF_INET6 && !ip6_is_unspec(p.src6);
}

bool route(DaveosTcpPacket& p, bool& local) {
  if (p.family == DAVEOS_AF_INET) {
    return Ipv4::tcp_route(p.dst, p.src, local);
  }
#if DAVEOS_CONFIG_IPV6
  if (p.family == DAVEOS_AF_INET6) {
    return Ipv6::tcp_route(p.dst6, p.src6, local);
  }
#endif
  return false;
}

void send_segment(DaveosTcpPacket& p, std::span<const uint8_t> data) {
  bool local = false;
  if (!valid_segment(p, data) || !route(p, local)) return;
  /* Keep loopback visible to AF_PACKET, including keepalive probes. Select
   * lo explicitly since a 127/8 source need not equal lo's primary address.
   * Cross-interface local traffic must never go out on the wire. */
  if (local && p.family == DAVEOS_AF_INET && (p.dst >> 24) == 127 &&
      (p.src >> 24) == 127) {
    (void)Ipv4::send(p.src, p.dst, kTcp, data, 0, "lo");
  } else if (local) {
    service_tcp_input(p, data);
  } else if (p.family == DAVEOS_AF_INET) {
    (void)Ipv4::send(p.src, p.dst, kTcp, data, /*timeout_ms=*/0);
  } else {
    (void)Ipv6::send(p.src6, p.dst6, kTcp, data);
  }
}

}  // namespace

bool service_tcp_active(const ServiceEndpoint& ep) {
  IrqSave irq;
  return g_netd.get() == &ep && !ep.dead() && Ns::current_net() == Ns::init_net();
}

KStatus service_tcp_start(ServiceEndpoint& ep) {
  if (!ep.is_tcp() || Ns::current_net() != Ns::init_net()) {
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
    auto id = scheduler.create("tcp-rx", publish_worker, nullptr, 9, stack,
                               THREAD_KSTACK_SIZE);
    if (!id) {
      thread_free_kstack(stack);
      return kerr(id.error());
    }
    g_started = true;
  }
  IrqSave irq;
  if (ep.dead()) return kerr(KError::Io);
  g_netd = KRefPtr<ServiceEndpoint>::share(&ep);
  return kok();
}

KStatus service_tcp_route(ServiceEndpoint& ep, DaveosTcpPacket& p) {
  if (!service_tcp_active(ep)) return kerr(KError::Io);
  // IP selects an unspecified source or verifies a specific bind address.
  bool local = false;
  return route(p, local) ? kok() : kerr(KError::Inval);
}

void service_tcp_input(const DaveosTcpPacket& p, std::span<const uint8_t> data) {
  IrqSave irq;
  if (!g_netd || g_netd->dead() || Ns::rx_net() != Ns::init_net() ||
      !valid_segment(p, data) || g_count == kSlots ||
      data.size() > kBudget - g_used) {
    return;
  }
  const size_t tail = (g_offset + g_used) % kBudget;
  std::memcpy(g_bytes + tail, data.data(), data.size());
  g_pending[(g_head + g_count) % kSlots] = {p, g_generation, data.size()};
  g_used += data.size();
  ++g_count;
  if (g_waiter) {
    scheduler.wake(*g_waiter);
    g_waiter = nullptr;
  }
}

void service_tcp_drain(ServiceEndpoint& ep) {
  /* Syscall only. Serialize the single private scratch buffer even across a
   * device wakeup. Never parse a header or transmit from writable mappings. */
  static uint8_t bytes[kMaxSegment];
  MutexGuard guard(g_drain_lock);
  auto& rx = ep.rx_frames();
  bool freed = false;
  for (int n = 0; n < PrivateChannel::kSlots && service_tcp_active(ep); ++n) {
    PrivateChannel::Message msg;
    const auto taken = rx.take(&msg);
    if (taken == PrivateChannel::Taken::Empty) break;
    freed = true;
    if (taken == PrivateChannel::Taken::Corrupt) continue;
    DaveosTcpPacket packet;
    if (msg.size < sizeof(packet) + 20 ||
        msg.size > sizeof(packet) + sizeof(bytes)) {
      rx.release(msg);
      continue;
    }
    const size_t size = msg.size - sizeof(packet);
    std::memcpy(&packet, msg.data, sizeof(packet));
    std::memcpy(bytes, msg.data + sizeof(packet), size);
    rx.release(msg);
    send_segment(packet, {bytes, size});
  }
  if (freed) rx.wake();
}

#endif
