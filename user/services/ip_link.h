#pragma once

#include "ethernet_frame.h"
#include "net/net_addr.h"
#include "net_service.h"
#include "net_transport.h"

namespace netd {

struct Link {
  // Independent incarnations: an IPv6 update must not invalidate ARP, or vice versa.
  uint64_t id4, id6;
  uint64_t cookie, nic_generation;
  char name[16];
  Mac mac;
  uint32_t addr, mask, gateway;
  Addr6 addr6, gateway6;
  uint8_t prefix;

  bool lo() const { return std::strcmp(name, "lo") == 0; }

  // A pending neighbor lookup must not migrate onto a replacement link.
  // Single-shot sends (TCP) perform a fresh route lookup each time.
  static bool pin(uint64_t id, uint64_t* incarnation) {
    if (!incarnation) return true;
    if (!*incarnation) *incarnation = id;
    return *incarnation == id;
  }
};

// Borrowed frames are valid only during the call. Local transmission is
// queued, so a reply cannot reenter a transport while it mutates a socket.
class IpLink {
 public:
  virtual std::span<Link> links() = 0;
  virtual uint64_t now_ms() = 0;
  virtual int accept_udp(const Link& link, bool local) = 0;
  virtual int frame(Link&, uint64_t ns, EthernetFrame ethernet, bool local) = 0;
  virtual void deliver(Link&, uint64_t ns, const Addr&, const Addr&,
                       uint8_t protocol, Bytes data) = 0;
  virtual void pong(uint32_t token, const Addr& src) = 0;
  virtual void changed6(Link&) = 0;

 protected:
  ~IpLink() = default;
};

}  // namespace netd
