#pragma once

/*
 * zlib inflate (RFC 1950 wrapper around RFC 1951). Squashfs gzip blocks
 * use this framing. Output is written into a caller buffer with a hard cap.
 */

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace zlib_inflate {

inline constexpr size_t kMaxOut = 1024u * 1024u;

namespace detail {

struct Bits {
  const uint8_t* p;
  const uint8_t* end;
  uint64_t acc = 0;
  int n = 0;
  bool ok = true;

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
  uint16_t symbols[288]{};
  int nsym = 0;

  bool build(const uint8_t* lengths, int n) {
    memset(count, 0, sizeof(count));
    max_len = 0;
    nsym = 0;
    if (n < 0 || n > 288) {
      return false;
    }
    for (int i = 0; i < n; i++) {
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
    uint16_t next[16]{};
    int off = 0;
    for (int len = 1; len <= 15; len++) {
      next[len] = static_cast<uint16_t>(off);
      off += count[len];
    }
    nsym = off;
    for (int i = 0; i < n; i++) {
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
        return symbols[static_cast<size_t>(base +
                                           static_cast<int>(code - first[len]))];
      }
      base += n;
    }
    return -1;
  }
};

inline constexpr int kLenBase[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
inline constexpr int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                      1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                      4, 4, 4, 4, 5, 5, 5, 5, 0};
inline constexpr int kDistBase[30] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
inline constexpr int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2,  2,  3,  3,
                                       4, 4, 5, 5, 6, 6, 7, 7,  8,  8,
                                       9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
inline constexpr uint8_t kClenOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                           11, 4,  12, 3, 13, 2, 14, 1, 15};

struct Out {
  uint8_t* p;
  size_t cap;
  size_t n = 0;

  bool push(uint8_t b) {
    if (n >= cap) {
      return false;
    }
    p[n++] = b;
    return true;
  }

  bool copy_match(int length, int dist) {
    if (dist <= 0 || static_cast<size_t>(dist) > n || length < 0) {
      return false;
    }
    if (n + static_cast<size_t>(length) > cap) {
      return false;
    }
    for (int i = 0; i < length; i++) {
      p[n] = p[n - static_cast<size_t>(dist)];
      n++;
    }
    return true;
  }
};

inline bool inflate_codes(Bits* in, const Huff& lit, const Huff& dist, Out* out) {
  for (;;) {
    int sym = lit.decode(*in);
    if (sym < 0) {
      return false;
    }
    if (sym < 256) {
      if (!out->push(static_cast<uint8_t>(sym))) {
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
    if (!in->ok || !out->copy_match(length, distance)) {
      return false;
    }
  }
}

inline bool inflate_block(Bits* in, Out* out) {
  uint32_t bfinal = in->get(1);
  uint32_t btype = in->get(2);
  (void)bfinal;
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
      if (!out->push(static_cast<uint8_t>(in->get(8)))) {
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
  return inflate_codes(in, lit, dist, out);
}

}  // namespace detail

/* Inflate one zlib stream into |out|. |*out_len| is the produced size. */
inline bool zlib(const uint8_t* in, size_t n, uint8_t* out, size_t out_cap,
                 size_t* out_len) {
  if (in == nullptr || out == nullptr || out_len == nullptr || n < 6 ||
      out_cap == 0 || out_cap > kMaxOut) {
    return false;
  }
  uint8_t cmf = in[0];
  uint8_t flg = in[1];
  if ((cmf & 0x0f) != 8 || ((static_cast<uint32_t>(cmf) << 8) | flg) % 31u != 0) {
    return false;
  }
  if ((flg & 0x20) != 0) {
    return false; /* preset dictionary */
  }
  detail::Bits bits{in + 2, in + n};
  detail::Out dst{out, out_cap, 0};
  for (;;) {
    uint32_t bfinal = bits.get(1);
    if (!bits.ok) {
      return false;
    }
    bits.acc = (bits.acc << 1) | bfinal;
    bits.n += 1;
    if (!detail::inflate_block(&bits, &dst)) {
      return false;
    }
    if (bfinal != 0) {
      break;
    }
  }
  *out_len = dst.n;
  return true;
}

}  // namespace zlib_inflate
