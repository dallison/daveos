#include "netlink_wire.h"

#include "inet.h"
#include "ipv4.h"

#include <cstdio>
#include <cstring>

namespace {

using namespace netlink;

class NetlinkCheck {
 public:
  void run();

 private:
  [[noreturn]] static void fail(const char* reason) {
    printf("netlink FAIL: %s\n", reason);
    for (;;) {}
  }

  void send(const MessageBuilder& request);
  [[nodiscard]] Bytes receive();
  void dump(uint16_t type, uint32_t seq);
  void inspect(const MessageReader& message);
  [[nodiscard]] bool ack(uint32_t seq, int32_t expected);
  [[nodiscard]] bool gateway(uint32_t address, uint32_t seq);
  void check_errors();
  void check_batch();
  static void check_unicast();

  std::unique_ptr<NlSock> socket_ = NlSock::create(DAVEOS_NETLINK_ROUTE);
  std::array<uint8_t, kDatagramSize> buffer_;
  uint32_t loopback_ = 0;
  bool address_ = false;
  bool local_route_ = false;
  bool link_route_ = false;
};

void NetlinkCheck::send(const MessageBuilder& request) {
  const auto bytes = request.bytes();
  auto n = socket_->send_kbuf(bytes, nullptr);
  if (bytes.empty() || !n || static_cast<size_t>(*n) != bytes.size()) fail("send");
}

Bytes NetlinkCheck::receive() {
  NlAddr src;
  auto n = socket_->recv_kbuf(buffer_, src);
  if (!n || *n <= 0 || src.port != 0) fail("kernel reply");
  return {buffer_.data(), static_cast<size_t>(*n)};
}

void NetlinkCheck::dump(uint16_t type, uint32_t seq) {
  MessageBuilder request(type, DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_DUMP,
                         seq, socket_->port());
  if (type == DAVEOS_RTM_GETLINK) {
    request.append(DaveIfInfoMsg{});
  } else if (type == DAVEOS_RTM_GETADDR) {
    request.append(uint8_t{DAVEOS_AF_INET});
  } else {
    DaveRtMsg route{};
    route.rtm_family = DAVEOS_AF_INET;
    request.append(route);
  }
  send(request);
  for (size_t i = 0; i < kMaxReplies; ++i) {
    MessageReader message(receive());
    while (message.next()) {
      const auto& header = message.header();
      if (!message.valid() || header.nlmsg_seq != seq ||
          header.nlmsg_pid != socket_->port() || !(header.nlmsg_flags & DAVEOS_NLM_F_MULTI)) {
        fail("dump header");
      }
      if (header.nlmsg_type == DAVEOS_NLMSG_DONE) return;
      inspect(message);
    }
  }
  fail("missing dump terminator");
}

void NetlinkCheck::inspect(const MessageReader& message) {
  switch (message.header().nlmsg_type) {
    case DAVEOS_RTM_NEWLINK: {
      const auto info = message.body<DaveIfInfoMsg>();
      if (!info) fail("link trunc");
      const auto attrs = message.attributes<DaveIfInfoMsg>();
      if (attrs.name(DAVEOS_IFLA_IFNAME) != "lo") return;
      constexpr auto flags = DAVEOS_IFF_LOOPBACK | DAVEOS_IFF_UP;
      if ((info->ifi_flags & flags) != flags || info->ifi_index <= 0 ||
          attrs.number(DAVEOS_IFLA_MTU).value_or(0) != 65536) fail("lo link");
      loopback_ = info->ifi_index;
      break;
    }
    case DAVEOS_RTM_NEWADDR: {
      const auto info = message.body<DaveIfAddrMsg>();
      if (!info) fail("addr trunc");
      const auto attrs = message.attributes<DaveIfAddrMsg>();
      if (info->ifa_index == loopback_ && info->ifa_prefixlen == 8 &&
          attrs.ipv4(DAVEOS_IFA_ADDRESS).value_or(0) == 0x7f000001u) {
        address_ = true;
      }
      break;
    }
    case DAVEOS_RTM_NEWROUTE: {
      const auto route = message.body<DaveRtMsg>();
      if (!route) fail("route trunc");
      const auto attrs = message.attributes<DaveRtMsg>();
      if (attrs.number(DAVEOS_RTA_OIF).value_or(0) != loopback_) return;
      const auto dst = attrs.ipv4(DAVEOS_RTA_DST).value_or(0);
      if (route->rtm_dst_len == 32 && route->rtm_type == DAVEOS_RTN_LOCAL &&
          dst == 0x7f000001u) local_route_ = true;
      if (route->rtm_dst_len == 8 && route->rtm_type == DAVEOS_RTN_UNICAST &&
          dst == 0x7f000000u) link_route_ = true;
      break;
    }
    default:
      fail("unexpected dump message");
  }
}

bool NetlinkCheck::ack(uint32_t seq, int32_t expected) {
  MessageReader reply(receive());
  if (!reply.next() || !reply.valid()) return false;
  const auto error = reply.body<int32_t>();
  return reply.header().nlmsg_type == DAVEOS_NLMSG_ERROR &&
         reply.header().nlmsg_seq == seq && error && *error == expected;
}

bool NetlinkCheck::gateway(uint32_t address, uint32_t seq) {
  MessageBuilder request(address ? DAVEOS_RTM_NEWROUTE : DAVEOS_RTM_DELROUTE,
                         DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_ACK, seq, socket_->port());
  DaveRtMsg info{};
  info.rtm_family = DAVEOS_AF_INET;
  info.rtm_table = DAVEOS_RT_TABLE_MAIN;
  info.rtm_protocol = address ? DAVEOS_RTPROT_STATIC : 0;
  info.rtm_scope = DAVEOS_RT_SCOPE_UNIVERSE;
  info.rtm_type = DAVEOS_RTN_UNICAST;
  request.append(info);
  if (address) request.ipv4(DAVEOS_RTA_GATEWAY, address);
  request.number(DAVEOS_RTA_OIF, loopback_);
  send(request);
  Ipv4::IfConfig cfg;
  return ack(seq, 0) && Ipv4::get_ifconfig("lo", cfg) && cfg.gateway == address &&
         cfg.addr == 0x7f000001u;
}

void NetlinkCheck::check_errors() {
  // Exercise an invalid first message independently of the builder.
  const DaveNlMsgHdr bad{0xffffffffu, DAVEOS_RTM_GETLINK, DAVEOS_NLM_F_REQUEST, 6, 0};
  auto n = socket_->send_kbuf({reinterpret_cast<const uint8_t*>(&bad), sizeof(bad)}, nullptr);
  if (n || n.error() != KError::Inval) fail("bad length");

  MessageBuilder request(DAVEOS_RTM_NEWADDR, DAVEOS_NLM_F_REQUEST, 7, socket_->port());
  DaveIfAddrMsg addr{};
  addr.ifa_index = loopback_;
  addr.ifa_family = DAVEOS_AF_INET;
  request.append(addr);
  request.append(DaveNlAttr{2, DAVEOS_IFA_LOCAL});
  send(request);
  if (!ack(7, -DAVEOS_EINVAL)) fail("short attribute");
}

void NetlinkCheck::check_batch() {
  // The name attribute ends on an odd byte. The following header starts on
  // a four-byte boundary, and its invalid length must not wrap the cursor.
  MessageBuilder link(DAVEOS_RTM_GETLINK, DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_ACK,
                      8, socket_->port());
  link.append(DaveIfInfoMsg{});
  link.name(DAVEOS_IFLA_IFNAME, "lo");
  const auto bytes = link.bytes();
  constexpr size_t offset = 40;
  if (bytes.size() != offset - 1) fail("name padding");
  const DaveNlMsgHdr bad{0xffffffffu, DAVEOS_RTM_GETADDR, DAVEOS_NLM_F_REQUEST, 9, 0};
  uint8_t batch[offset + sizeof(bad)]{};
  std::memcpy(batch, bytes.data(), bytes.size());
  std::memcpy(batch + offset, &bad, sizeof(bad));
  auto n = socket_->send_kbuf(batch, nullptr);
  if (!n || *n != sizeof(batch)) fail("batch send");

  MessageReader reply(receive());
  if (!reply.next() || !reply.valid() || reply.header().nlmsg_type != DAVEOS_RTM_NEWLINK ||
      reply.header().nlmsg_seq != 8 || reply.header().nlmsg_flags ||
      reply.attributes<DaveIfInfoMsg>().name(DAVEOS_IFLA_IFNAME) != "lo") {
    fail("named link");
  }
  for (uint32_t seq : {8u, 9u}) {
    if (!reply.next() || !reply.valid() || reply.header().nlmsg_type != DAVEOS_NLMSG_ERROR ||
        reply.header().nlmsg_seq != seq ||
        reply.body<int32_t>().value_or(1) != (seq == 8 ? 0 : -DAVEOS_EINVAL)) {
      fail("batch ACK order");
    }
  }
  if (reply.next()) fail("extra batch reply");
}

void NetlinkCheck::check_unicast() {
  auto a = NlSock::create(DAVEOS_NETLINK_ROUTE);
  auto b = NlSock::create(DAVEOS_NETLINK_ROUTE);
  if (!a || !b || !a->bind_port(0, 0)) fail("pair");
  auto duplicate = b->bind_port(a->port(), 0);
  if (duplicate || duplicate.error() != KError::Exist || !b->bind_port(0, 0)) {
    fail("duplicate port");
  }
  const uint8_t ping[] = {1, 2, 3, 4};
  NlAddr to{b->port(), 0};
  auto sent = a->send_kbuf(ping, &to);
  uint8_t got[sizeof(ping)]{};
  NlAddr src;
  auto received = b->recv_kbuf(got, src);
  if (!sent || *sent != 4 || !received || *received != 4 || src.port != a->port() ||
      std::memcmp(got, ping, sizeof(got))) {
    fail("unicast");
  }
  b.reset();
  auto replacement = NlSock::create(DAVEOS_NETLINK_ROUTE);
  if (!replacement || !replacement->bind_port(to.port, 0)) fail("port reuse");
}

void NetlinkCheck::run() {
  if (!socket_ || !socket_->bind_port(0, 0)) fail("socket");
  dump(DAVEOS_RTM_GETLINK, 1);
  if (!loopback_) fail("lo link");
  dump(DAVEOS_RTM_GETADDR, 2);
  if (!address_) fail("lo addr");
  dump(DAVEOS_RTM_GETROUTE, 3);
  if (!local_route_ || !link_route_) fail("lo route");

  Ipv4::IfConfig saved;
  if (!Ipv4::get_ifconfig("lo", saved)) fail("lo cfg");
  const uint32_t want = saved.gateway == 0x0a000202u ? 0x0a000203u : 0x0a000202u;
  const bool set = gateway(want, 4);
  const bool cleared = set && gateway(0, 5);
  if (!Ipv4::set_ifconfig("lo", saved)) fail("gateway restore");
  if (!set) fail("gateway set");
  if (!cleared) fail("gateway clear");
  check_errors();
  check_batch();
  check_unicast();
}

}  // namespace

void netlink_self_check() {
  NetlinkCheck check;
  check.run();
  printf("netlink ok\n");
}
