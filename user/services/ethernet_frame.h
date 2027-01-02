#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace netd {

// Borrowed for a synchronous send. The first span includes the entire
// Ethernet header and may contain the whole frame. Neither span aliases
// the destination lease, so capture remains possible after publication.
struct EthernetFrame {
  std::span<const uint8_t> header;
  std::span<const uint8_t> payload{};

  bool fits(size_t limit) const {
    return header.size() >= 14 && header.size() <= limit &&
           payload.size() <= limit - header.size();
  }
  size_t size() const { return header.size() + payload.size(); }

  void copy_to(void* dst) const {
    std::memcpy(dst, header.data(), header.size());
    if (!payload.empty())
      std::memcpy(static_cast<uint8_t*>(dst) + header.size(), payload.data(), payload.size());
  }
};

}  // namespace netd
