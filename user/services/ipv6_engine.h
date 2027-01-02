#pragma once

#include "ip_link.h"

#include <array>

namespace netd {

// One netd event loop owns this stack. Only link IDs, never pointers into
// links() or spans into receive buffers, survive a call.
class Ipv6Engine {
 public:
  explicit Ipv6Engine(IpLink& io) : io_(io) {}

  static Addr6 link_local(Mac mac);
  int route(Addr& src, const Addr& dst, std::string_view device, bool tcp, uint64_t ns);
  int send(const Addr& src, const Addr& dst, uint8_t proto, Bytes data,
           std::string_view device, uint64_t ns, uint64_t* link = nullptr);
  int ping(const Addr& dst, uint32_t token, uint64_t ns, uint64_t& link);
  void input(Link& link, uint64_t ns, Bytes ethernet);

 private:
  static constexpr uint16_t kEthType = 0x86dd;
  static constexpr size_t kHeader = 14 + 40, kMaxFrame = 14 + 1500;
  static constexpr size_t kMaxPayload = 65535, kFragHeader = 8;
  static constexpr size_t kChunk = (kMaxFrame - kHeader - kFragHeader) / 8 * 8;
  static constexpr uint8_t kFragment = 44, kIcmp = 58;
  static constexpr uint8_t kEcho = 128, kReply = 129;
  static constexpr uint8_t kRa = 134, kNs = 135, kNa = 136;
  static constexpr uint8_t kHop = 64, kNdHop = 255;

  struct Path {
    Link* link;
    uint64_t ns;
    Addr6 src, dst;
    bool local;
  };
  struct Neighbor {
    uint64_t link, learned;
    Addr6 ip;
    Mac mac;
  };
  struct Probe {
    uint64_t link, ns;
    Addr6 local, peer;
    uint32_t token;
  };
  struct Assembly {
    uint64_t link, ns, started;
    Addr6 src, dst;
    uint32_t id;
    uint8_t proto;
    size_t received, end, total;
    // All fragment starts and all non-final ends are eight-byte aligned.
    uint8_t have[(kMaxPayload + 7) / 8];
    uint8_t data[kMaxPayload];
  };

  IpLink& io_;
  std::array<Neighbor, 64> neighbors_{};
  std::array<Probe, 64> probes_{};
  std::array<Assembly, 4> assemblies_{};
  size_t next_probe_ = 0;
  uint32_t next_fragment_ = 1;

  static Addr address(const Addr6& ip);
  static bool unicast(const Addr6& ip);

  // Link holds the preferred address. A configured global address or a
  // SLAAC prefix does not remove the interface's link-local address.
  static Addr6 scoped(const Link& link);
  static bool owns(const Link& link, const Addr6& ip);
  bool owned_here(const Addr6& ip);
  static bool for_us(const Link& link, const Addr6& dst);
  static bool on_link(const Link& link, const Addr6& dst);
  static Addr6 source(const Link& link, const Addr6& dst);
  int select(Path& path, const Addr& from, const Addr& to, std::string_view device,
             bool tcp, uint64_t ns);

  // Private namespaces only use lo, which never learns or resolves neighbors.
  void learn(const Link& link, const Addr6& ip, Mac mac);
  int output(const Path& path, uint8_t proto, Bytes data);
  int emit(const Path& path, Mac mac, uint8_t proto, uint8_t hop, Bytes data);
  int neighbor_message(const Path& path, Mac mac, const Addr6& target, uint8_t type);
  void discovery(Link& link, Mac mac, const Addr6& src, const Addr6& dst, Bytes body);
  void upper(Link& link, uint64_t ns, Mac mac, const Addr6& src, const Addr6& dst,
             uint8_t proto, uint8_t hop, Bytes data, bool fragmented);
  void reassemble(Link& link, uint64_t ns, Mac mac, const Addr6& src, const Addr6& dst,
                  uint8_t hop, Bytes data);
};

}  // namespace netd
