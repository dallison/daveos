#pragma once

#include "net/net_addr.h"
#include "net_service.h"
#include "net_transport.h"

#include <cerrno>
#include <davecc_daveos_syscalls.h>
#include <deque>
#include <memory>
#include <new>
#include <vector>

namespace netd {

struct Datagram {
  Addr src;
  size_t size = 0;
  std::unique_ptr<uint8_t[]> bytes;
};

struct UdpSocket {
  uint64_t id = 0, netns = 0;
  Addr local{}, peer{};  // Nonzero port means bound / connected respectively.
  char device[16]{};
  std::deque<Datagram> inbox;
  size_t queued = 0;

  void consume() {
    queued -= inbox.front().size;
    inbox.pop_front();
  }
};

struct UdpOutput {
  Addr src, dst;
  uint8_t header[DAVEOS_UDP_HEADER]{};
};

// One event loop owns every socket. Neither the Subspace input slot nor
// the request payload survives its callback.
class UdpEngine {
 public:
  explicit UdpEngine(Transport& io) : io_(io) {}

  UdpSocket* find(uint64_t id) {
    for (auto& s : sockets_) if (s->id == id) return s.get();
    return nullptr;
  }

  int open(uint64_t id, uint64_t netns, uint32_t family) {
    if (!id || find(id) || (family != kInet && family != kInet6)) return -EINVAL;
    if (sockets_.size() >= kSocketLimit) return -ENOMEM;
    std::unique_ptr<UdpSocket> s(new (std::nothrow) UdpSocket());
    if (!s) return -ENOMEM;
    s->id = id;
    s->netns = netns;
    s->local.family = family;
    sockets_.push_back(std::move(s));
    return 0;
  }

  void release(UdpSocket& sock) {
    for (auto& s : sockets_) {
      if (s.get() != &sock) continue;
      if (&s != &sockets_.back()) s = std::move(sockets_.back());
      sockets_.pop_back();
      return;
    }
  }

  int bind(UdpSocket& s, Addr addr) {
    if (addr.family != s.local.family || s.local.port) return -EINVAL;
    if (addr.port) {
      if (port_owner(s.netns, addr)) return -EEXIST;
    } else {
      for (unsigned n = 0; n < 16384; ++n) {
        addr.port = next_port_++;
        if (!next_port_) next_port_ = 49152;
        // An IPv4-mapped reply must not land on a native IPv4 listener.
        if (!port_owner(s.netns, addr, /*any_family=*/true)) break;
        addr.port = 0;
      }
      if (!addr.port) return -ENOMEM;
    }
    s.local = addr;
    return 0;
  }

  int connect(UdpSocket& s, const Addr& peer) {
    if (!peer.port || peer.family != s.local.family) return -EINVAL;
    if (int rc = ensure_bound(s)) return rc;
    s.peer = peer;
    return 0;
  }

  int prepare(UdpSocket& s, const Addr& peer, Bytes payload, UdpOutput& tx) {
    if (!peer.port || s.local.family != peer.family ||
        payload.size() > DAVEOS_UDP_MAX_PAYLOAD) return -EINVAL;
    if (int rc = ensure_bound(s)) return rc;
    tx.src = s.local;
    tx.dst = peer;
    if (peer.family == kInet6 && Addr6::load(peer.ipv6).v4_mapped()) {
      const auto local = Addr6::load(s.local.ipv6);
      if (!local.unspec() && !local.v4_mapped()) return -EINVAL;
      tx.src.family = tx.dst.family = kInet;
      tx.src.ipv4 = local.mapped_v4();
      tx.dst.ipv4 = Addr6::load(peer.ipv6).mapped_v4();
    }
    if (int rc = io_.udp_source(tx.src, tx.dst, s.device, s.netns)) return rc;
    put_be16(tx.header, tx.src.port);
    put_be16(tx.header + 2, tx.dst.port);
    put_be16(tx.header + 4, sizeof(tx.header) + payload.size());
    put_be16(tx.header + 6, 0);
    const uint16_t sum = checksum(tx.src, tx.dst, tx.header, payload);
    put_be16(tx.header + 6, sum ? sum : 0xffff);
    return 0;
  }

  void input(uint64_t ns, const char* device, Addr src, Addr dst, Bytes udp) {
    if (udp.size() < DAVEOS_UDP_HEADER) return;
    const auto length = be16(udp.data() + 4);
    if (length < DAVEOS_UDP_HEADER || length > udp.size() ||
        length > DAVEOS_UDP_HEADER + DAVEOS_UDP_MAX_PAYLOAD) return;
    const auto payload = udp.subspan(DAVEOS_UDP_HEADER, length - DAVEOS_UDP_HEADER);
    if (be16(udp.data() + 6)) {
      if (checksum(src, dst, udp.first(DAVEOS_UDP_HEADER), payload)) return;
    } else if (src.family == kInet6) {
      return;  // Only IPv4 permits an absent checksum.
    }
    src.port = be16(udp.data());
    dst.port = be16(udp.data() + 2);
    if (!dst.port) return;
    auto* s = match(ns, device, dst);
    if (!s && dst.family == kInet) {
      // A native IPv4 listener takes precedence over a dual-stack bind.
      src.family = dst.family = kInet6;
      Addr6::from_v4(src.ipv4).store(src.ipv6);
      Addr6::from_v4(dst.ipv4).store(dst.ipv6);
      s = match(ns, device, dst);
    }
    if (!s || (s->peer.port && !(s->peer == src))) return;
    // Bound both bytes and count: zero-length datagrams are real messages.
    if (s->queued + payload.size() > 256 * 1024 || s->inbox.size() >= 512) return;
    Datagram d{};
    d.src = src;
    d.size = payload.size();
    if (d.size) {
      d.bytes.reset(new (std::nothrow) uint8_t[d.size]);
      if (!d.bytes) return;
      std::memcpy(d.bytes.get(), payload.data(), d.size);
    }
    s->inbox.push_back(std::move(d));
    s->queued += payload.size();
    io_.ready(s->id);
  }

  size_t snapshot(uint64_t netns, daveos_sockinfo* rows, size_t limit) const {
    size_t n = 0;
    for (const auto& s : sockets_) {
      if (n == limit) break;
      if (s->netns != netns || !s->local.port) continue;
      rows[n++] = {DAVEOS_NETSTAT_UDP, s->peer.port ? 1u : 0u, s->local.ipv4,
                   s->peer.ipv4, s->local.port, s->peer.port};
    }
    return n;
  }

 private:
  Transport& io_;
  uint16_t next_port_ = 49152;
  std::vector<std::unique_ptr<UdpSocket>> sockets_;

  int ensure_bound(UdpSocket& s) { return s.local.port ? 0 : bind(s, s.local); }

  UdpSocket* port_owner(uint64_t netns, const Addr& a, bool any_family = false) {
    for (auto& s : sockets_) {
      if (s->netns == netns && s->local.port == a.port &&
          (any_family || s->local.family == a.family))
        return s.get();
    }
    return nullptr;
  }

  UdpSocket* match(uint64_t ns, const char* device, const Addr& dst) {
    auto* s = port_owner(ns, dst);
    if (!s || (!s->local.any() && !(s->local == dst))) return nullptr;
    if (s->device[0] && std::strncmp(s->device, device, sizeof(s->device)))
      return nullptr;
    return s;
  }

  static uint16_t checksum(const Addr& src, const Addr& dst, Bytes header, Bytes body) {
    uint32_t sum = kIpProtoUdp + header.size() + body.size();
    if (src.family == kInet) {
      sum += (src.ipv4 >> 16) + (src.ipv4 & 0xffffu);
      sum += (dst.ipv4 >> 16) + (dst.ipv4 & 0xffffu);
    } else {
      sum = csum_add(sum, src.ipv6);
      sum = csum_add(sum, dst.ipv6);
    }
    return csum_fold(csum_add(csum_add(sum, header), body));
  }
};

}  // namespace netd
