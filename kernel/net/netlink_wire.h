#pragma once

#include "netlink.h"

#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

// Internal codec shared by the route handler and the boot self-check. Headers
// and integer attributes are native-endian; IPv4 attributes are network-order.
namespace netlink {

using Bytes = std::span<const uint8_t>;
inline constexpr size_t kDatagramSize = 4096;
inline constexpr size_t kMaxReplies = 8;

constexpr size_t aligned(size_t n) { return (n + 3) & ~size_t{3}; }

class Attributes {
 public:
  explicit Attributes(Bytes data) : data_(data) {}

  [[nodiscard]] Bytes find(uint16_t type) const;
  [[nodiscard]] std::optional<uint32_t> number(uint16_t type) const;
  [[nodiscard]] std::optional<uint32_t> ipv4(uint16_t type) const;
  [[nodiscard]] std::string_view name(uint16_t type) const;

 private:
  Bytes data_;
};

// Iterates a datagram without casting potentially unaligned wire bytes to
// objects. A malformed length leaves the offending header available for ACK.
class MessageReader {
 public:
  explicit MessageReader(Bytes datagram) : remaining_(datagram) {}

  [[nodiscard]] bool next();
  [[nodiscard]] const DaveNlMsgHdr& header() const { return header_; }
  [[nodiscard]] bool valid() const { return valid_; }

  template <class T>
  [[nodiscard]] std::optional<T> body() const {
    static_assert(std::is_trivially_copyable_v<T>);
    if (payload_.size() < sizeof(T)) return std::nullopt;
    T value;
    std::memcpy(&value, payload_.data(), sizeof(T));
    return value;
  }

  template <class T>
  [[nodiscard]] Attributes attributes() const {
    constexpr size_t offset = aligned(sizeof(T));
    return Attributes(payload_.size() < offset ? Bytes{} : payload_.subspan(offset));
  }

 private:
  Bytes remaining_;
  DaveNlMsgHdr header_{};
  Bytes payload_;
  bool valid_ = false;
};

class MessageBuilder {
 public:
  MessageBuilder(uint16_t type, uint16_t flags, uint32_t seq, uint32_t port);

  template <class T>
  void append(const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    write({reinterpret_cast<const uint8_t*>(&value), sizeof(T)});
  }

  void attribute(uint16_t type, Bytes value);
  void number(uint16_t type, uint32_t value);
  void ipv4(uint16_t type, uint32_t address);
  void name(uint16_t type, const char* value);

  // An overflow invalidates the whole message, never a partial reply.
  [[nodiscard]] Bytes bytes() const;

 private:
  void write(Bytes value);
  std::array<uint8_t, 512> buffer_{};
  uint32_t size_ = 0;
  bool valid_ = true;
};

}  // namespace netlink
