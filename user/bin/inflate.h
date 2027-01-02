#pragma once

/*
 * Gzip inflate (RFC 1952 + RFC 1951) and raw RFC 1951 streams, as used by
 * ZIP method 8. The output is capped so a corrupt size cannot grow without
 * bound.
 */

#include <cstdint>
#include <cstring>
#include <vector>

namespace inflate {

inline constexpr size_t kMaxOut = 128u * 1024u * 1024u;

struct Result {
  bool ok = false;
  std::vector<uint8_t> data;
};

namespace detail {

struct Bits {
  const uint8_t* p;
  const uint8_t* end;
  uint64_t acc = 0;
  int n = 0;
  bool ok = true;
  size_t max_out = kMaxOut;

  void need(int k) {
    while (ok && n < k) {
      if (p >= end) {
        ok = false;
        return;
      }
      acc |= static_cast<uint64_t>(*p++) << n;
      n += 8;
    }
  }

  uint32_t get(int k) {
    need(k);
    if (!ok || k <= 0) {
      return 0;
    }
    uint32_t v = static_cast<uint32_t>(acc & ((uint64_t{1} << k) - 1u));
    acc >>= k;
    n -= k;
    return v;
  }

  void align() {
    int drop = n & 7;
    acc >>= drop;
    n -= drop;
  }
};

struct Huff {
  int max_len = 0;
  uint16_t count[16]{};
  uint16_t first[16]{};
  std::vector<uint16_t> symbols;

  bool build(const uint8_t* lengths, int nsym) {
    std::memset(count, 0, sizeof(count));
    max_len = 0;
    for (int i = 0; i < nsym; i++) {
      int len = lengths[i];
      if (len < 0 || len > 15) {
        return false;
      }
      if (len != 0) {
        count[len]++;
        if (len > max_len) {
          max_len = len;
        }
      }
    }
    int left = 1;
    for (int len = 1; len <= 15; len++) {
      left <<= 1;
      left -= count[len];
      if (left < 0) {
        return false;
      }
    }
    uint16_t code = 0;
    for (int len = 1; len <= 15; len++) {
      code = static_cast<uint16_t>((code + count[len - 1]) << 1);
      first[len] = code;
    }
    int total = 0;
    for (int len = 1; len <= 15; len++) {
      total += count[len];
    }
    symbols.assign(static_cast<size_t>(total), 0);
    uint16_t next[16]{};
    int off = 0;
    for (int len = 1; len <= 15; len++) {
      next[len] = static_cast<uint16_t>(off);
      off += count[len];
    }
    for (int i = 0; i < nsym; i++) {
      int len = lengths[i];
      if (len == 0) {
        continue;
      }
      symbols[next[len]++] = static_cast<uint16_t>(i);
    }
    return true;
  }

  int decode(Bits& in) const {
    uint32_t code = 0;
    int base = 0;
    for (int len = 1; len <= max_len; len++) {
      code = (code << 1) | in.get(1);
      if (!in.ok) {
        return -1;
      }
      int n = count[len];
      if (n != 0 && code >= first[len] && code < first[len] + n) {
        return symbols[static_cast<size_t>(base + static_cast<int>(code - first[len]))];
      }
      base += n;
    }
    return -1;
  }
};

inline constexpr int kLenBase[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
inline constexpr int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                      2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
inline constexpr int kDistBase[30] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
inline constexpr int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2,  2,  3,  3,  4,  4,  5,  5,  6,
                                       6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

inline constexpr uint8_t kClenOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                           11, 4,  12, 3, 13, 2, 14, 1, 15};

inline bool push(std::vector<uint8_t>* out, uint8_t b, size_t limit) {
  if (out->size() >= limit) {
    return false;
  }
  out->push_back(b);
  return true;
}

inline bool copy_match(std::vector<uint8_t>* out, int length, int dist,
                       size_t limit) {
  if (dist <= 0 || static_cast<size_t>(dist) > out->size() || length < 0) {
    return false;
  }
  if (out->size() + static_cast<size_t>(length) > limit) {
    return false;
  }
  size_t start = out->size();
  out->resize(start + static_cast<size_t>(length));
  for (int i = 0; i < length; i++) {
    (*out)[start + static_cast<size_t>(i)] =
        (*out)[start + static_cast<size_t>(i) - static_cast<size_t>(dist)];
  }
  return true;
}

inline bool inflate_codes(Bits* in, const Huff& lit, const Huff& dist,
                          std::vector<uint8_t>* out) {
  for (;;) {
    int sym = lit.decode(*in);
    if (sym < 0) {
      return false;
    }
    if (sym < 256) {
      if (!push(out, static_cast<uint8_t>(sym), in->max_out)) {
        return false;
      }
      continue;
    }
    if (sym == 256) {
      return true;
    }
    int li = sym - 257;
    if (li < 0 || li >= 29) {
      return false;
    }
    int length = kLenBase[li] + static_cast<int>(in->get(kLenExtra[li]));
    int di = dist.decode(*in);
    if (di < 0 || di >= 30 || !in->ok) {
      return false;
    }
    int distance = kDistBase[di] + static_cast<int>(in->get(kDistExtra[di]));
    if (!in->ok || !copy_match(out, length, distance, in->max_out)) {
      return false;
    }
  }
}

inline bool inflate_block(Bits* in, std::vector<uint8_t>* out) {
  uint32_t bfinal = in->get(1);
  uint32_t btype = in->get(2);
  if (!in->ok) {
    return false;
  }
  if (btype == 0) {
    in->align();
    uint32_t len = in->get(16);
    uint32_t nlen = in->get(16);
    if (!in->ok || nlen != (len ^ 0xffffu)) {
      return false;
    }
    for (uint32_t i = 0; i < len; i++) {
      if (!push(out, static_cast<uint8_t>(in->get(8)), in->max_out)) {
        return false;
      }
    }
    return in->ok;
  }

  Huff lit;
  Huff dist;
  if (btype == 1) {
    uint8_t ll[288];
    uint8_t dd[32];
    for (int i = 0; i < 288; i++) {
      if (i <= 143) {
        ll[i] = 8;
      } else if (i <= 255) {
        ll[i] = 9;
      } else if (i <= 279) {
        ll[i] = 7;
      } else {
        ll[i] = 8;
      }
    }
    for (int i = 0; i < 32; i++) {
      dd[i] = 5;
    }
    if (!lit.build(ll, 288) || !dist.build(dd, 32)) {
      return false;
    }
  } else if (btype == 2) {
    int nlit = static_cast<int>(in->get(5)) + 257;
    int ndist = static_cast<int>(in->get(5)) + 1;
    int nclen = static_cast<int>(in->get(4)) + 4;
    if (!in->ok || nlit > 286 || ndist > 32 || nclen > 19) {
      return false;
    }
    uint8_t clen[19]{};
    for (int i = 0; i < nclen; i++) {
      clen[kClenOrder[i]] = static_cast<uint8_t>(in->get(3));
    }
    if (!in->ok) {
      return false;
    }
    Huff cl;
    if (!cl.build(clen, 19)) {
      return false;
    }
    uint8_t lens[286 + 32]{};
    int filled = 0;
    int need = nlit + ndist;
    while (filled < need) {
      int sym = cl.decode(*in);
      if (sym < 0 || !in->ok) {
        return false;
      }
      if (sym < 16) {
        lens[filled++] = static_cast<uint8_t>(sym);
        continue;
      }
      uint8_t rep = 0;
      int count = 0;
      if (sym == 16) {
        if (filled == 0) {
          return false;
        }
        rep = lens[filled - 1];
        count = static_cast<int>(in->get(2)) + 3;
      } else if (sym == 17) {
        count = static_cast<int>(in->get(3)) + 3;
      } else if (sym == 18) {
        count = static_cast<int>(in->get(7)) + 11;
      } else {
        return false;
      }
      if (!in->ok || filled + count > need) {
        return false;
      }
      for (int i = 0; i < count; i++) {
        lens[filled++] = rep;
      }
    }
    if (!lit.build(lens, nlit) || !dist.build(lens + nlit, ndist)) {
      return false;
    }
  } else {
    return false;
  }
  if (!inflate_codes(in, lit, dist, out)) {
    return false;
  }
  return true;
}

inline uint32_t crc32(const uint8_t* data, size_t n) {
  uint32_t c = 0xffffffffu;
  for (size_t i = 0; i < n; i++) {
    c ^= data[i];
    for (int k = 0; k < 8; k++) {
      uint32_t mask = 0u - (c & 1u);
      c = (c >> 1) ^ (0xedb88320u & mask);
    }
  }
  return c ^ 0xffffffffu;
}

inline uint32_t load_le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace detail

/* Inflate one gzip member. |consumed| receives the number of input bytes
 * used, including the trailer, when non-null. */
inline Result gzip(const uint8_t* in, size_t n, size_t* consumed) {
  Result r;
  if (n < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8) {
    return r;
  }
  uint8_t flg = in[3];
  if ((flg & 0xe0) != 0) {
    return r;
  }
  size_t pos = 10;
  if ((flg & 4) != 0) {
    if (pos + 2 > n) {
      return r;
    }
    uint16_t xlen = static_cast<uint16_t>(in[pos] | (in[pos + 1] << 8));
    pos += 2u + xlen;
  }
  if ((flg & 8) != 0) {
    while (pos < n && in[pos] != 0) {
      pos++;
    }
    pos++;
  }
  if ((flg & 16) != 0) {
    while (pos < n && in[pos] != 0) {
      pos++;
    }
    pos++;
  }
  if ((flg & 2) != 0) {
    pos += 2;
  }
  if (pos >= n) {
    return r;
  }
  detail::Bits bits{in + pos, in + n};
  bool cont = true;
  while (cont) {
    /* Peek the final-block flag, then put the bit back. inflate_block reads
     * the block header itself. */
    uint32_t bfinal = bits.get(1);
    if (!bits.ok) {
      return r;
    }
    bits.acc = (bits.acc << 1) | bfinal;
    bits.n += 1;
    if (!detail::inflate_block(&bits, &r.data)) {
      return r;
    }
    cont = bfinal == 0;
  }
  /* Byte-align and account for bits still buffered. */
  size_t unused_bytes = static_cast<size_t>(bits.n / 8);
  const uint8_t* tail = bits.p - unused_bytes;
  if (tail < in + pos || static_cast<size_t>(in + n - tail) < 8) {
    return r;
  }
  uint32_t crc = detail::load_le32(tail);
  uint32_t isize = detail::load_le32(tail + 4);
  if (crc != detail::crc32(r.data.data(), r.data.size())) {
    return r;
  }
  if (isize != static_cast<uint32_t>(r.data.size())) {
    return r;
  }
  r.ok = true;
  if (consumed != nullptr) {
    *consumed = static_cast<size_t>(tail + 8 - in);
  }
  return r;
}

/* Inflate one raw RFC 1951 stream. ZIP method 8 uses this framing. */
inline Result raw(const uint8_t* in, size_t n, size_t max_out = kMaxOut) {
  Result r;
  if (n > 0 && in == nullptr) {
    return r;
  }
  detail::Bits bits{in, in + n};
  bits.max_out = max_out < kMaxOut ? max_out : kMaxOut;
  bool cont = true;
  while (cont) {
    uint32_t bfinal = bits.get(1);
    if (!bits.ok) {
      return r;
    }
    bits.acc = (bits.acc << 1) | bfinal;
    bits.n += 1;
    if (!detail::inflate_block(&bits, &r.data)) {
      return r;
    }
    cont = bfinal == 0;
  }
  r.ok = true;
  return r;
}

}  // namespace inflate
