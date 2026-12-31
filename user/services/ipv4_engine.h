#pragma once

#include "ip_link.h"

namespace netd {

// Owned by the netd event loop. Only link IDs survive a callback: an address
// change or device replacement must not inherit neighbors or partial packets.
class Ipv4Engine {
 public:
  explicit Ipv4Engine(IpLink& io) : io_(io) {}

  int route(Addr& src, const Addr& dst, std::string_view device, bool tcp, uint64_t ns);
  int send(const Addr& src, const Addr& dst, uint8_t proto, Bytes data,
           std::string_view device, uint64_t ns, uint64_t* link = nullptr);
  int ping(const Addr& dst, uint32_t token, uint64_t ns, uint64_t& link);
  void input(Link& link, uint64_t ns, Bytes ethernet);

  // Only the synthetic receive queue can vouch for a loopback source on
  // another interface. A packet's Ethernet source is not proof of origin.
  void input(Link& link, uint64_t ns, Bytes ethernet, bool local);

 private:
  static constexpr size_t kEth = 14, kHeader = 20, kMtu = 1500;
  static constexpr size_t kChunk = (kMtu - kHeader) / 8 * 8;
  static constexpr size_t kMaxPayload = 65535 - kHeader;
  static constexpr size_t kProbes = 64;
  static constexpr uint16_t kEthIp = 0x0800, kEthArp = 0x0806;
  static constexpr uint8_t kIcmp = 1;

  struct Route {
    Link* link;
    uint32_t src, next;
    bool local;
  };

  struct Probe {
    uint64_t link, ns;
    uint32_t address, peer, token;
  };

  static bool owns(const Link& link, Addr4 ip);
  static bool unicast(const Link& link, Addr4 ip);
  Link* owner(Addr4 ip);
  Link* pick(Addr4 dst);
  int select(const Addr& from, const Addr& to, std::string_view device, bool tcp,
             uint64_t ns, Route& path);

  struct Neighbor {
    uint64_t id, expires;
    uint32_t ip;
    Mac mac;
  };

  void learn(Link& link, Addr4 ip, const Mac& mac);
  bool lookup(Link& link, uint32_t ip, Mac& mac);
  int arp(Link& link, uint32_t target, const Mac* peer);
  void receive_arp(Link& link, const Mac& sender, Bytes data);
  int output(const Route& path, uint64_t ns, uint32_t dst, uint8_t proto, Bytes data);
  int transmit(Link& link, uint64_t ns, bool local, const Mac& mac, uint32_t src,
               uint32_t dst, uint8_t proto, Bytes data);
  void deliver(Link& link, uint64_t ns, bool local, const Mac& sender, Addr4 src,
               Addr4 dst, uint8_t proto, Bytes data);

  struct Assembly {
    uint64_t expires = 0;
    uint64_t ns, link;
    bool local;
    Addr4 src, dst;
    uint8_t proto;
    uint16_t id;
    size_t limit, high, total, received;
    uint8_t data[kMaxPayload];
    // Offsets and all non-final lengths are multiples of eight. Only the
    // last block can be short; count each covered block exactly once.
    uint8_t have[(kMaxPayload + 7) / 8];
  };

  void reassemble(Link& link, uint64_t ns, bool local, const Mac& sender, Addr4 src,
                  Addr4 dst, uint8_t proto, uint16_t id, size_t ihl, size_t offset,
                  bool more, Bytes piece);

  IpLink& io_;
  uint16_t next_id_ = 1;
  size_t next_probe_ = 0;
  Probe probes_[kProbes]{};
  Neighbor neighbors_[256]{};
  Assembly assemblies_[4];
};

}  // namespace netd
