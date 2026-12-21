#pragma once

/*
 * zlib compress (RFC 1950 wrapper around RFC 1951). Squashfs gzip blocks
 * use this framing. LZ77 matches are coded with the fixed Huffman tables.
 */

#include <cstdint>
#include <cstring>
#include <vector>

namespace deflate {

namespace detail {

inline constexpr int kWin = 32768;
inline constexpr int kMinMatch = 3;
inline constexpr int kMaxMatch = 258;
inline constexpr int kHashBits = 15;
inline constexpr int kHashSize = 1 << kHashBits;
inline constexpr int kMaxChain = 128;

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

struct BitWriter {
  std::vector<uint8_t>* out = nullptr;
  uint32_t acc = 0;
  int n = 0;

  void put(uint32_t bits, int k) {
    acc |= bits << n;
    n += k;
    while (n >= 8) {
      out->push_back(static_cast<uint8_t>(acc & 0xffu));
      acc >>= 8;
      n -= 8;
    }
  }

  void flush() {
    if (n > 0) {
      out->push_back(static_cast<uint8_t>(acc & 0xffu));
      acc = 0;
      n = 0;
    }
  }
};

inline void put_huff(BitWriter* w, uint32_t code, int len) {
  for (int i = len - 1; i >= 0; i--) {
    w->put((code >> i) & 1u, 1);
  }
}

inline void fixed_lit(int sym, uint32_t* code, int* len) {
  if (sym <= 143) {
    *len = 8;
    *code = static_cast<uint32_t>(0x30 + sym);
  } else if (sym <= 255) {
    *len = 9;
    *code = static_cast<uint32_t>(0x190 + (sym - 144));
  } else if (sym <= 279) {
    *len = 7;
    *code = static_cast<uint32_t>(sym - 256);
  } else {
    *len = 8;
    *code = static_cast<uint32_t>(0xc0 + (sym - 280));
  }
}

inline int length_code(int len) {
  for (int i = 0; i < 28; i++) {
    int span = 1 << kLenExtra[i];
    if (len < kLenBase[i] + span) {
      return i;
    }
  }
  return 28;
}

inline int dist_code(int dist) {
  for (int i = 0; i < 29; i++) {
    int span = 1 << kDistExtra[i];
    if (dist < kDistBase[i] + span) {
      return i;
    }
  }
  return 29;
}

inline uint32_t hash3(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 10) ^
         (static_cast<uint32_t>(p[1]) << 5) ^ static_cast<uint32_t>(p[2]);
}

inline uint32_t adler32(const uint8_t* p, size_t n) {
  uint32_t s1 = 1;
  uint32_t s2 = 0;
  for (size_t i = 0; i < n; i++) {
    s1 = (s1 + p[i]) % 65521u;
    s2 = (s2 + s1) % 65521u;
  }
  return (s2 << 16) | s1;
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

inline void put_le32(std::vector<uint8_t>* out, uint32_t v) {
  out->push_back(static_cast<uint8_t>(v & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
  out->push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

}  // namespace detail

/* Append a raw RFC 1951 deflate stream for |n| bytes. Empty input is valid. */
inline bool raw(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  if (out == nullptr || (n > 0 && in == nullptr)) {
    return false;
  }

  detail::BitWriter bits;
  bits.out = out;
  bits.put(1, 1); /* BFINAL */
  bits.put(1, 2); /* BTYPE = fixed Huffman */

  std::vector<int> head(static_cast<size_t>(detail::kHashSize), -1);
  std::vector<int> prev(n > 0 ? n : 1, -1);

  auto insert = [&](size_t pos) {
    if (pos + 2 >= n) {
      return;
    }
    uint32_t h = detail::hash3(in + pos) & (detail::kHashSize - 1);
    prev[pos] = head[h];
    head[h] = static_cast<int>(pos);
  };

  size_t i = 0;
  while (i < n) {
    int best_len = 0;
    int best_dist = 0;
    if (i + 2 < n) {
      uint32_t h = detail::hash3(in + i) & (detail::kHashSize - 1);
      int cand = head[h];
      int chain = 0;
      int max_len = static_cast<int>(n - i);
      if (max_len > detail::kMaxMatch) {
        max_len = detail::kMaxMatch;
      }
      while (cand >= 0 && chain < detail::kMaxChain) {
        int dist = static_cast<int>(i) - cand;
        if (dist <= 0 || dist > detail::kWin) {
          break;
        }
        int len = 0;
        while (len < max_len && in[cand + len] == in[i + len]) {
          len++;
        }
        if (len >= detail::kMinMatch && len > best_len) {
          best_len = len;
          best_dist = dist;
          if (len == max_len) {
            break;
          }
        }
        cand = prev[static_cast<size_t>(cand)];
        chain++;
      }
    }

    if (best_len >= detail::kMinMatch) {
      int lc = detail::length_code(best_len);
      uint32_t code = 0;
      int clen = 0;
      detail::fixed_lit(257 + lc, &code, &clen);
      detail::put_huff(&bits, code, clen);
      if (detail::kLenExtra[lc] > 0) {
        bits.put(static_cast<uint32_t>(best_len - detail::kLenBase[lc]),
                 detail::kLenExtra[lc]);
      }
      int dc = detail::dist_code(best_dist);
      detail::put_huff(&bits, static_cast<uint32_t>(dc), 5);
      if (detail::kDistExtra[dc] > 0) {
        bits.put(static_cast<uint32_t>(best_dist - detail::kDistBase[dc]),
                 detail::kDistExtra[dc]);
      }
      for (int k = 0; k < best_len; k++) {
        insert(i + static_cast<size_t>(k));
      }
      i += static_cast<size_t>(best_len);
    } else {
      uint32_t code = 0;
      int clen = 0;
      detail::fixed_lit(in[i], &code, &clen);
      detail::put_huff(&bits, code, clen);
      insert(i);
      i++;
    }
  }

  uint32_t eob = 0;
  int eob_len = 0;
  detail::fixed_lit(256, &eob, &eob_len);
  detail::put_huff(&bits, eob, eob_len);
  bits.flush();
  return true;
}

/* Compress |n| bytes into a zlib stream. Empty input is valid. */
inline bool zlib(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  if (out == nullptr || (n > 0 && in == nullptr)) {
    return false;
  }
  out->clear();
  /* CMF/FLG: deflate, 32 KiB window, default compression, no dictionary. */
  out->push_back(0x78);
  out->push_back(0x01);
  if (!raw(in, n, out)) {
    return false;
  }
  uint32_t adler = detail::adler32(in, n);
  out->push_back(static_cast<uint8_t>((adler >> 24) & 0xffu));
  out->push_back(static_cast<uint8_t>((adler >> 16) & 0xffu));
  out->push_back(static_cast<uint8_t>((adler >> 8) & 0xffu));
  out->push_back(static_cast<uint8_t>(adler & 0xffu));
  return true;
}

/* Compress |n| bytes into a gzip member (RFC 1952). Empty input is valid. */
inline bool gzip(const uint8_t* in, size_t n, std::vector<uint8_t>* out) {
  if (out == nullptr || (n > 0 && in == nullptr)) {
    return false;
  }
  out->clear();
  /* ID1 ID2 CM FLG MTIME XFL OS: deflate, no flags, Unix. */
  const uint8_t hdr[10] = {0x1f, 0x8b, 0x08, 0x00, 0x00,
                           0x00, 0x00, 0x00, 0x00, 0x03};
  out->insert(out->end(), hdr, hdr + 10);
  if (!raw(in, n, out)) {
    return false;
  }
  detail::put_le32(out, detail::crc32(in, n));
  detail::put_le32(out, static_cast<uint32_t>(n));
  return true;
}

}  // namespace deflate
