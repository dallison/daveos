#include "netlink_wire.h"

#include <algorithm>
#include <bit>

namespace netlink {

static_assert(sizeof(DaveNlMsgHdr) == 16);
static_assert(sizeof(DaveNlAttr) == 4);
static_assert(sizeof(DaveIfInfoMsg) == 16);
static_assert(sizeof(DaveIfAddrMsg) == 8);
static_assert(sizeof(DaveRtMsg) == 12);
static_assert(sizeof(DaveSockaddrNl) == 12);

static constexpr uint32_t network_order(uint32_t value) {
  if constexpr (std::endian::native == std::endian::little) {
    return std::byteswap(value);
  }
  return value;
}

Bytes Attributes::find(uint16_t type) const {
  auto rest = data_;
  while (rest.size() >= sizeof(DaveNlAttr)) {
    DaveNlAttr attr;
    std::memcpy(&attr, rest.data(), sizeof(attr));
    if (attr.nla_len < sizeof(attr) || attr.nla_len > rest.size()) break;
    if ((attr.nla_type & 0x3fff) == type) {
      return rest.subspan(sizeof(attr), attr.nla_len - sizeof(attr));
    }
    const auto step = aligned(attr.nla_len);
    if (step > rest.size()) break;
    rest = rest.subspan(step);
  }
  return {};
}

std::optional<uint32_t> Attributes::number(uint16_t type) const {
  const auto bytes = find(type);
  uint32_t value;
  if (bytes.size() < sizeof(value)) return std::nullopt;
  std::memcpy(&value, bytes.data(), sizeof(value));
  return value;
}

std::optional<uint32_t> Attributes::ipv4(uint16_t type) const {
  auto value = number(type);
  if (value) *value = network_order(*value);
  return value;
}

std::string_view Attributes::name(uint16_t type) const {
  const auto bytes = find(type);
  if (bytes.empty()) return {};
  size_t n = 0;
  while (n < bytes.size() && n < 15 && bytes[n]) ++n;
  return {reinterpret_cast<const char*>(bytes.data()), n};
}

bool MessageReader::next() {
  if (remaining_.size() < sizeof(header_)) return false;
  std::memcpy(&header_, remaining_.data(), sizeof(header_));
  const size_t len = header_.nlmsg_len;
  valid_ = len >= sizeof(header_) && len <= remaining_.size();
  if (!valid_) {
    payload_ = {};
    remaining_ = {};
    return true;
  }
  payload_ = remaining_.subspan(sizeof(header_), len - sizeof(header_));
  // The last message may omit its trailing alignment padding.
  remaining_ = remaining_.subspan(std::min(aligned(len), remaining_.size()));
  return true;
}

MessageBuilder::MessageBuilder(uint16_t type, uint16_t flags, uint32_t seq,
                               uint32_t port) {
  append(DaveNlMsgHdr{sizeof(DaveNlMsgHdr), type, flags, seq, port});
}

void MessageBuilder::write(Bytes value) {
  if (!valid_ || value.size() > buffer_.size() - size_) {
    valid_ = false;
    return;
  }
  if (!value.empty()) std::memcpy(buffer_.data() + size_, value.data(), value.size());
  size_ += value.size();
  std::memcpy(buffer_.data(), &size_, sizeof(size_));
}

void MessageBuilder::attribute(uint16_t type, Bytes value) {
  // The zero-filled gaps between attributes count toward nlmsg_len, but
  // padding after the last attribute belongs only to the enclosing datagram.
  size_ = aligned(size_);
  if (value.size() > buffer_.size() - sizeof(DaveNlAttr)) {
    valid_ = false;
    return;
  }
  append(DaveNlAttr{static_cast<uint16_t>(sizeof(DaveNlAttr) + value.size()), type});
  write(value);
}

void MessageBuilder::number(uint16_t type, uint32_t value) {
  attribute(type, {reinterpret_cast<const uint8_t*>(&value), sizeof(value)});
}

void MessageBuilder::ipv4(uint16_t type, uint32_t address) {
  number(type, network_order(address));
}

void MessageBuilder::name(uint16_t type, const char* value) {
  attribute(type, {reinterpret_cast<const uint8_t*>(value), std::strlen(value) + 1});
}

Bytes MessageBuilder::bytes() const {
  return valid_ ? Bytes{buffer_.data(), size_} : Bytes{};
}

}  // namespace netlink
