#pragma once

#include "net/tcp_wire.h"

#include <string_view>

namespace netd {

using tcp_wire::kIpProtoTcp;
constexpr uint8_t kIpProtoUdp = 17;
constexpr uint32_t kInet = 2, kInet6 = 10;
constexpr size_t kMss = 1460, kMss6 = 1440;
constexpr size_t kSocketLimit = 1024;
using Bytes = std::span<const uint8_t>;

struct Addr {
  uint32_t family = kInet;
  uint32_t ipv4 = 0;
  uint8_t ipv6[16]{};
  uint16_t port = 0;

  bool any() const {
    constexpr uint8_t zero[16]{};
    return family == kInet ? ipv4 == 0 : std::memcmp(ipv6, zero, 16) == 0;
  }
  bool operator==(const Addr& b) const {
    return family == b.family && port == b.port &&
           (family == kInet ? ipv4 == b.ipv4
                            : std::memcmp(ipv6, b.ipv6, 16) == 0);
  }
  size_t mss() const { return family == kInet6 ? kMss6 : kMss; }
};

struct Transport {
  virtual int route(Addr& local, const Addr& peer) = 0;
  virtual int udp_source(Addr& local, const Addr& peer, std::string_view device,
                         uint64_t netns) = 0;
  virtual void emit(const Addr& src, const Addr& dst, Bytes tcp) = 0;
  virtual void ready(uint64_t id) = 0;

 protected:
  ~Transport() = default;
};

}  // namespace netd
