#pragma once

#include "net_service.h"
#include "net_transport.h"

#include <davecc_daveos_syscalls.h>
#include <deque>
#include <memory>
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

  void consume();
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

  UdpSocket* find(uint64_t id);
  int open(uint64_t id, uint64_t netns, uint32_t family);
  void release(UdpSocket& sock);
  int bind(UdpSocket& s, Addr addr);
  int connect(UdpSocket& s, const Addr& peer);
  int prepare(UdpSocket& s, const Addr& peer, Bytes payload, UdpOutput& tx);
  void input(uint64_t ns, const char* device, Addr src, Addr dst, Bytes udp);
  size_t snapshot(uint64_t netns, std::span<daveos_sockinfo> rows) const;

 private:
  Transport& io_;
  uint16_t next_port_ = 49152;
  std::vector<std::unique_ptr<UdpSocket>> sockets_;

  int ensure_bound(UdpSocket& s);
  UdpSocket* port_owner(uint64_t netns, const Addr& a, bool any_family = false);
  UdpSocket* match(uint64_t ns, const char* device, const Addr& dst);
  static uint16_t checksum(const Addr& src, const Addr& dst, Bytes header, Bytes body);
};

}  // namespace netd
