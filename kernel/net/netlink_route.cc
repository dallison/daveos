#include "netlink_wire.h"

#include "inet.h"
#include "ipv4.h"
#include "irqsave.h"
#include "net.h"

#include <bit>
#include <cstring>
#include <inplace_vector>
#include <new>
#include <utility>

namespace {

using namespace netlink;

// Assemble complete datagrams before taking the socket lock. Only the exact
// number of bytes charged to the inbox survives a request.
class ReplyBatch {
 public:
  struct Reply {
    std::unique_ptr<uint8_t[]> data;
    uint32_t size;
  };

  [[nodiscard]] bool add(const MessageBuilder& message) {
    const auto bytes = message.bytes();
    const auto step = aligned(bytes.size());
    if (bytes.empty() || step > kDatagramSize) return false;
    if (used_ + step > kDatagramSize && !flush()) return false;
    if (!buffer_) {
      buffer_.reset(new (std::nothrow) uint8_t[kDatagramSize]);
      if (!buffer_) return false;
    }
    std::memcpy(buffer_.get() + used_, bytes.data(), bytes.size());
    std::memset(buffer_.get() + used_ + bytes.size(), 0, step - bytes.size());
    used_ += step;
    return true;
  }

  [[nodiscard]] bool flush() {
    if (!used_) return true;
    auto reply = replies_.try_emplace_back();
    if (!reply) return false;
    reply->data.reset(new (std::nothrow) uint8_t[used_]);
    if (!reply->data) return false;
    std::memcpy(reply->data.get(), buffer_.get(), used_);
    reply->size = std::exchange(used_, 0);
    return true;
  }

  [[nodiscard]] std::span<Reply> replies() {
    return {replies_.data(), replies_.size()};
  }

 private:
  std::inplace_vector<Reply, kMaxReplies> replies_;
  std::unique_ptr<uint8_t[]> buffer_;
  uint32_t used_ = 0;
};

struct Interface {
  int index;
  char name[16]{};
  Mac mac{};
  bool loopback;
  Ipv4::IfConfig cfg{};

  [[nodiscard]] uint32_t flags() const {
    const auto kind = loopback ? DAVEOS_IFF_LOOPBACK
                               : DAVEOS_IFF_BROADCAST | DAVEOS_IFF_MULTICAST;
    return cfg.configured ? kind | DAVEOS_IFF_UP | DAVEOS_IFF_RUNNING : kind;
  }

  [[nodiscard]] uint8_t prefix() const { return std::countl_one(cfg.netmask); }
  [[nodiscard]] bool addressed() const { return cfg.configured && cfg.addr; }
};

// One snapshot per message, not per send: a later request in the same
// datagram must observe a preceding address or gateway change.
class Interfaces {
 public:
  Interfaces() {
    const size_t count = NetRegistry::count();
    for (size_t i = 0; i < count; ++i) {
      auto* dev = NetRegistry::at(i);
      if (!dev || !dev->name() || !dev->name()[0]) continue;
      auto iface = entries_.try_emplace_back();
      if (!iface) break;
      iface->index = static_cast<int>(i) + 1;
      std::string_view(dev->name()).copy(iface->name, sizeof(iface->name) - 1);
      dev->mac(iface->mac.bytes.data());
      iface->loopback = std::strcmp(iface->name, "lo") == 0;
      if (!Ipv4::get_ifconfig(iface->name, iface->cfg)) iface->cfg = {};
    }
  }

  [[nodiscard]] const auto& all() const { return entries_; }

  [[nodiscard]] const Interface* find(int index, std::string_view name = {}) const {
    for (const auto& iface : entries_) {
      if (index > 0 ? iface.index == index : name == iface.name) return &iface;
    }
    return nullptr;
  }

  [[nodiscard]] const Interface* route(int index, std::optional<uint32_t> gateway) const {
    if (index > 0) return find(index);
    const Interface* fallback = nullptr;
    for (const auto& iface : entries_) {
      if (gateway) {
        if (iface.cfg.gateway == *gateway) return &iface;
      } else if (iface.cfg.configured) {
        if (!iface.loopback) return &iface;
        if (!fallback) fallback = &iface;
      }
    }
    return fallback;
  }

 private:
  std::inplace_vector<Interface, 32> entries_;
};

// Protocol errors become NLMSG_ERROR messages. A false result instead
// indicates that the reply could not be built and send must fail.
class RouteRequest {
 public:
  RouteRequest(const MessageReader& message, uint32_t port, ReplyBatch& batch)
      : message_(message), header_(message.header()), port_(port), batch_(batch) {}

  [[nodiscard]] bool run();

 private:
  [[nodiscard]] bool dump() const { return header_.nlmsg_flags & DAVEOS_NLM_F_ROOT; }
  [[nodiscard]] bool status(int32_t error);
  [[nodiscard]] bool success() {
    return !(header_.nlmsg_flags & DAVEOS_NLM_F_ACK) || status(0);
  }
  [[nodiscard]] bool get(const Interfaces& interfaces);
  [[nodiscard]] bool change_address(const Interfaces& interfaces);
  [[nodiscard]] bool change_route(const Interfaces& interfaces);
  [[nodiscard]] bool link(const Interface& iface);
  [[nodiscard]] bool address(const Interface& iface);
  [[nodiscard]] bool routes(const Interface& iface);
  [[nodiscard]] bool route(const Interface& iface, const DaveRtMsg& info,
                           std::optional<uint32_t> destination);

  const MessageReader& message_;
  const DaveNlMsgHdr& header_;
  uint32_t port_;
  ReplyBatch& batch_;
};

bool RouteRequest::status(int32_t error) {
  MessageBuilder reply(DAVEOS_NLMSG_ERROR, 0, header_.nlmsg_seq, port_);
  reply.append(error);
  reply.append(header_);
  return batch_.add(reply);
}

bool RouteRequest::run() {
  if (!message_.valid() || !(header_.nlmsg_flags & DAVEOS_NLM_F_REQUEST)) {
    return status(-DAVEOS_EINVAL);
  }
  const Interfaces interfaces;
  switch (header_.nlmsg_type) {
    case DAVEOS_RTM_GETLINK:
    case DAVEOS_RTM_GETADDR:
    case DAVEOS_RTM_GETROUTE:
      return get(interfaces);
    case DAVEOS_RTM_NEWADDR:
    case DAVEOS_RTM_DELADDR:
      return change_address(interfaces);
    case DAVEOS_RTM_NEWROUTE:
    case DAVEOS_RTM_DELROUTE:
      return change_route(interfaces);
    default:
      return status(-DAVEOS_ENOTSUP);
  }
}

bool RouteRequest::get(const Interfaces& interfaces) {
  if (dump()) {
    for (const auto& iface : interfaces.all()) {
      switch (header_.nlmsg_type) {
        case DAVEOS_RTM_GETLINK:
          if (!link(iface)) return false;
          break;
        case DAVEOS_RTM_GETADDR:
          if (!address(iface)) return false;
          break;
        case DAVEOS_RTM_GETROUTE:
          if (!routes(iface)) return false;
          break;
      }
    }
    MessageBuilder done(DAVEOS_NLMSG_DONE, DAVEOS_NLM_F_MULTI, header_.nlmsg_seq, port_);
    done.append(int32_t{0});
    return batch_.add(done) && success();
  }
  if (header_.nlmsg_type == DAVEOS_RTM_GETLINK) {
    const auto info = message_.body<DaveIfInfoMsg>();
    if (!info) return status(-DAVEOS_ENODEV);
    const auto attrs = message_.attributes<DaveIfInfoMsg>();
    const auto* iface = interfaces.find(info->ifi_index, attrs.name(DAVEOS_IFLA_IFNAME));
    if (!iface) return status(-DAVEOS_ENODEV);
    return link(*iface) && success();
  }
  if (header_.nlmsg_type == DAVEOS_RTM_GETADDR) {
    const auto info = message_.body<DaveIfAddrMsg>();
    const auto* iface = info ? interfaces.find(info->ifa_index) : nullptr;
    if (!iface || !iface->cfg.configured) return status(-DAVEOS_ENODEV);
    return address(*iface) && success();
  }
  return status(-DAVEOS_ENOTSUP);
}

bool RouteRequest::change_address(const Interfaces& interfaces) {
  const auto info = message_.body<DaveIfAddrMsg>();
  if (!info || (info->ifa_family != DAVEOS_AF_INET && info->ifa_family != DAVEOS_AF_UNSPEC)) {
    return status(-DAVEOS_EINVAL);
  }
  const auto attrs = message_.attributes<DaveIfAddrMsg>();
  const auto* iface = interfaces.find(info->ifa_index, attrs.name(DAVEOS_IFA_LABEL));
  if (!iface) return status(-DAVEOS_ENODEV);
  auto addr = attrs.ipv4(DAVEOS_IFA_LOCAL);
  if (!addr) addr = attrs.ipv4(DAVEOS_IFA_ADDRESS);
  auto cfg = iface->cfg;
  if (header_.nlmsg_type == DAVEOS_RTM_DELADDR) {
    if (addr && *addr != cfg.addr) return status(-DAVEOS_EINVAL);
    cfg.addr = cfg.netmask = 0;
  } else {
    if (!addr) return status(-DAVEOS_EINVAL);
    cfg.addr = *addr;
    const auto prefix = info->ifa_prefixlen;
    cfg.netmask = !prefix ? 0 : prefix >= 32 ? 0xffffffffu : 0xffffffffu << (32 - prefix);
  }
  cfg.configured = cfg.addr != 0;
  if (!Ipv4::set_ifconfig(iface->name, cfg, Ipv4::Update::Address)) {
    return status(-DAVEOS_ENODEV);
  }
  return success();
}

bool RouteRequest::change_route(const Interfaces& interfaces) {
  const auto info = message_.body<DaveRtMsg>();
  if (!info || (info->rtm_family != DAVEOS_AF_INET && info->rtm_family != DAVEOS_AF_UNSPEC)) {
    return status(-DAVEOS_EINVAL);
  }
  if (info->rtm_dst_len) return status(-DAVEOS_ENOTSUP);
  const auto attrs = message_.attributes<DaveRtMsg>();
  const auto gateway = attrs.ipv4(DAVEOS_RTA_GATEWAY);
  const bool remove = header_.nlmsg_type == DAVEOS_RTM_DELROUTE;
  const auto* iface = interfaces.route(attrs.number(DAVEOS_RTA_OIF).value_or(0),
                                       remove ? gateway : std::nullopt);
  if (!iface) return status(-DAVEOS_ENODEV);
  if (!remove && !gateway.value_or(0)) return status(-DAVEOS_EINVAL);
  auto cfg = iface->cfg;
  cfg.gateway = remove ? 0 : *gateway;
  if (!Ipv4::set_ifconfig(iface->name, cfg, Ipv4::Update::Gateway)) {
    return status(-DAVEOS_ENODEV);
  }
  return success();
}

bool RouteRequest::link(const Interface& iface) {
  MessageBuilder reply(DAVEOS_RTM_NEWLINK, dump() ? DAVEOS_NLM_F_MULTI : 0,
                       header_.nlmsg_seq, port_);
  DaveIfInfoMsg info{};
  info.ifi_family = DAVEOS_AF_UNSPEC;
  info.ifi_type = iface.loopback ? DAVEOS_ARPHRD_LOOPBACK : DAVEOS_ARPHRD_ETHER;
  info.ifi_index = iface.index;
  info.ifi_flags = iface.flags();
  info.ifi_change = 0xffffffffu;
  reply.append(info);
  reply.name(DAVEOS_IFLA_IFNAME, iface.name);
  reply.attribute(DAVEOS_IFLA_ADDRESS, iface.mac.bytes);
  if (!iface.loopback) reply.attribute(DAVEOS_IFLA_BROADCAST, Mac::broadcast().bytes);
  reply.number(DAVEOS_IFLA_MTU, iface.loopback ? 65536 : 1500);
  const uint8_t state = iface.cfg.configured ? DAVEOS_IF_OPER_UP : DAVEOS_IF_OPER_DOWN;
  reply.attribute(DAVEOS_IFLA_OPERSTATE, {&state, 1});
  return batch_.add(reply);
}

bool RouteRequest::address(const Interface& iface) {
  if (!iface.addressed()) return true;
  MessageBuilder reply(DAVEOS_RTM_NEWADDR, dump() ? DAVEOS_NLM_F_MULTI : 0,
                       header_.nlmsg_seq, port_);
  DaveIfAddrMsg info{};
  info.ifa_family = DAVEOS_AF_INET;
  info.ifa_prefixlen = iface.prefix();
  info.ifa_scope = iface.loopback ? DAVEOS_RT_SCOPE_HOST : DAVEOS_RT_SCOPE_UNIVERSE;
  info.ifa_index = iface.index;
  reply.append(info);
  reply.ipv4(DAVEOS_IFA_ADDRESS, iface.cfg.addr);
  reply.ipv4(DAVEOS_IFA_LOCAL, iface.cfg.addr);
  reply.name(DAVEOS_IFA_LABEL, iface.name);
  if (!iface.loopback && info.ifa_prefixlen < 32) {
    reply.ipv4(DAVEOS_IFA_BROADCAST, iface.cfg.addr | ~iface.cfg.netmask);
  }
  return batch_.add(reply);
}

bool RouteRequest::route(const Interface& iface, const DaveRtMsg& info,
                         std::optional<uint32_t> destination) {
  MessageBuilder reply(DAVEOS_RTM_NEWROUTE, DAVEOS_NLM_F_MULTI, header_.nlmsg_seq, port_);
  reply.append(info);
  if (destination) {
    reply.ipv4(DAVEOS_RTA_DST, *destination);
  } else {
    reply.ipv4(DAVEOS_RTA_GATEWAY, iface.cfg.gateway);
  }
  reply.ipv4(DAVEOS_RTA_PREFSRC, iface.cfg.addr);
  reply.number(DAVEOS_RTA_OIF, iface.index);
  return batch_.add(reply);
}

bool RouteRequest::routes(const Interface& iface) {
  if (!iface.addressed()) return true;
  DaveRtMsg info{};
  info.rtm_family = DAVEOS_AF_INET;
  info.rtm_dst_len = 32;
  info.rtm_table = DAVEOS_RT_TABLE_MAIN;
  info.rtm_protocol = DAVEOS_RTPROT_KERNEL;
  info.rtm_scope = DAVEOS_RT_SCOPE_HOST;
  info.rtm_type = DAVEOS_RTN_LOCAL;
  if (!route(iface, info, iface.cfg.addr)) return false;

  info.rtm_type = DAVEOS_RTN_UNICAST;
  const auto prefix = iface.prefix();
  if (prefix && prefix < 32) {
    info.rtm_dst_len = prefix;
    info.rtm_scope = DAVEOS_RT_SCOPE_LINK;
    if (!route(iface, info, iface.cfg.addr & iface.cfg.netmask)) return false;
  }
  if (!iface.cfg.gateway) return true;
  info.rtm_dst_len = 0;
  info.rtm_protocol = DAVEOS_RTPROT_STATIC;
  info.rtm_scope = DAVEOS_RT_SCOPE_UNIVERSE;
  return route(iface, info, std::nullopt);
}

}  // namespace

KStatus NlSock::deliver_kernel(std::span<const uint8_t> data) {
  netlink::MessageReader message(data);
  ReplyBatch batch;
  bool received = false;
  while (message.next()) {
    if (!received && !message.valid()) return kerr(KError::Inval);
    if (!RouteRequest(message, port(), batch).run()) return kerr(KError::Nomem);
    received = true;
  }
  if (!received) return kerr(KError::Inval);
  if (!batch.flush()) return kerr(KError::Nomem);

  IrqSave lock;
  for (auto& reply : batch.replies()) {
    if (!enqueue_locked(0, std::move(reply.data), reply.size)) return kerr(KError::Nomem);
  }
  return kok();
}
