#pragma once

// TCP wire format shared by netd and the non-service TcpSock. No kernel
// types, scheduler, userspace accessors or IP stack dependencies here.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace tcp_wire {

constexpr size_t kTcpHdr = 20;
constexpr uint8_t kIpProtoTcp = 6;
constexpr uint8_t kFin = 1, kSyn = 2, kRst = 4, kPsh = 8, kAck = 16;

inline bool seq_lt(uint32_t a, uint32_t b) {
  return static_cast<int32_t>(a - b) < 0;
}

inline bool seq_le(uint32_t a, uint32_t b) {
  return static_cast<int32_t>(a - b) <= 0;
}

inline void put_be16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}

inline void put_be32(uint8_t* p, uint32_t v) {
  put_be16(p, static_cast<uint16_t>(v >> 16));
  put_be16(p + 2, static_cast<uint16_t>(v));
}

inline uint16_t be16(const uint8_t* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

inline uint32_t be32(const uint8_t* p) {
  return (uint32_t{be16(p)} << 16) | be16(p + 2);
}

// MSS option, or 536 when the SYN carries none (RFC 1122).
inline uint16_t parse_mss(std::span<const uint8_t> tcp, size_t doff) {
  uint16_t mss = 536;
  for (size_t i = kTcpHdr; i < doff;) {
    const uint8_t kind = tcp[i++];
    if (kind == 0) break;
    if (kind == 1) continue;
    if (i == doff || tcp[i] < 2 || i - 1 + tcp[i] > doff) break;
    if (kind == 2 && tcp[i] == 4) {
      mss = be16(&tcp[i + 1]);
      if (!mss) mss = 536;
    }
    i += tcp[i] - 1;
  }
  return mss;
}

inline uint32_t csum_add(uint32_t sum, std::span<const uint8_t> data) {
  for (size_t i = 0; i + 1 < data.size(); i += 2) sum += be16(data.data() + i);
  if (data.size() & 1u) sum += data.back() << 8;
  return sum;
}

inline uint16_t csum_fold(uint32_t sum) {
  while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
  return static_cast<uint16_t>(~sum);
}

inline uint16_t tcp_checksum(uint32_t src, uint32_t dst,
                             std::span<const uint8_t> seg) {
  uint32_t sum = kIpProtoTcp + static_cast<uint32_t>(seg.size());
  sum += (src >> 16) + (src & 0xffffu);
  sum += (dst >> 16) + (dst & 0xffffu);
  return csum_fold(csum_add(sum, seg));
}

// The caller supplies a zeroed buffer and fills the checksum after source
// selection. Return zero rather than constructing a truncated segment.
inline size_t encode(std::span<uint8_t> seg, uint16_t src, uint16_t dst,
                     uint32_t seq, uint32_t ack, uint8_t flags, uint16_t win,
                     uint16_t mss, std::span<const uint8_t> payload) {
  const size_t head = kTcpHdr + ((flags & kSyn) ? 4 : 0);
  if (seg.size() < head || payload.size() > seg.size() - head) return 0;
  put_be16(seg.data(), src);
  put_be16(seg.data() + 2, dst);
  put_be32(seg.data() + 4, seq);
  put_be32(seg.data() + 8, ack);
  seg[12] = static_cast<uint8_t>((head / 4) << 4);
  seg[13] = flags;
  put_be16(seg.data() + 14, win);
  if (flags & kSyn) {
    seg[20] = 2;
    seg[21] = 4;
    put_be16(seg.data() + 22, mss);
  }
  if (!payload.empty()) std::memcpy(seg.data() + head, payload.data(), payload.size());
  return head + payload.size();
}

}  // namespace tcp_wire
