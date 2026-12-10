#pragma once

/*
 * MD5, SHA-1, and the SHA-2 sizes used by md5sum and shasum.
 * Each context is plain data; call init before update.
 */

#include <cstdint>
#include <cstring>

namespace hash {

inline uint32_t load_le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint32_t load_be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t load_be64(const uint8_t* p) {
  return (static_cast<uint64_t>(load_be32(p)) << 32) | load_be32(p + 4);
}

inline void store_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

inline void store_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

inline void store_be64(uint8_t* p, uint64_t v) {
  store_be32(p, static_cast<uint32_t>(v >> 32));
  store_be32(p + 4, static_cast<uint32_t>(v));
}

inline uint32_t rotl32(uint32_t v, int n) {
  return (v << n) | (v >> (32 - n));
}

inline uint32_t rotr32(uint32_t v, int n) {
  return (v >> n) | (v << (32 - n));
}

inline uint64_t rotr64(uint64_t v, int n) {
  return (v >> n) | (v << (64 - n));
}

struct Md5 {
  uint32_t s[4];
  uint64_t bytes;
  uint8_t buf[64];
  int n;
};

inline void md5_block(uint32_t st[4], const uint8_t block[64]) {
  static constexpr uint32_t kT[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  static constexpr int kS[4][4] = {
      {7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
  uint32_t x[16];
  for (int i = 0; i < 16; i++) {
    x[i] = load_le32(block + i * 4);
  }
  uint32_t a = st[0];
  uint32_t b = st[1];
  uint32_t c = st[2];
  uint32_t d = st[3];
  for (int i = 0; i < 64; i++) {
    uint32_t f = 0;
    int g = 0;
    int round = i / 16;
    if (round == 0) {
      f = (b & c) | (~b & d);
      g = i;
    } else if (round == 1) {
      f = (b & d) | (c & ~d);
      g = (1 + 5 * i) & 15;
    } else if (round == 2) {
      f = b ^ c ^ d;
      g = (5 + 3 * i) & 15;
    } else {
      f = c ^ (b | ~d);
      g = (7 * i) & 15;
    }
    uint32_t t = a + f + x[g] + kT[i];
    int sh = kS[round][i & 3];
    a = d;
    d = c;
    c = b;
    b = b + rotl32(t, sh);
  }
  st[0] += a;
  st[1] += b;
  st[2] += c;
  st[3] += d;
}

inline void md5_init(Md5* h) {
  h->s[0] = 0x67452301u;
  h->s[1] = 0xefcdab89u;
  h->s[2] = 0x98badcfeu;
  h->s[3] = 0x10325476u;
  h->bytes = 0;
  h->n = 0;
}

inline void md5_update(Md5* h, const uint8_t* p, size_t n) {
  h->bytes += n;
  while (n > 0) {
    int room = 64 - h->n;
    size_t take = n < static_cast<size_t>(room) ? n : static_cast<size_t>(room);
    std::memcpy(h->buf + h->n, p, take);
    h->n += static_cast<int>(take);
    p += take;
    n -= take;
    if (h->n == 64) {
      md5_block(h->s, h->buf);
      h->n = 0;
    }
  }
}

inline void md5_final(Md5* h, uint8_t out[16]) {
  uint64_t bits = h->bytes << 3;
  uint8_t pad = 0x80;
  md5_update(h, &pad, 1);
  pad = 0;
  while (h->n != 56) {
    md5_update(h, &pad, 1);
  }
  uint8_t lenb[8];
  for (int i = 0; i < 8; i++) {
    lenb[i] = static_cast<uint8_t>(bits >> (8 * i));
  }
  md5_update(h, lenb, 8);
  for (int i = 0; i < 4; i++) {
    store_le32(out + i * 4, h->s[i]);
  }
}

struct Sha1 {
  uint32_t s[5];
  uint64_t bytes;
  uint8_t buf[64];
  int n;
};

inline void sha1_block(uint32_t st[5], const uint8_t block[64]) {
  uint32_t w[80];
  for (int i = 0; i < 16; i++) {
    w[i] = load_be32(block + i * 4);
  }
  for (int i = 16; i < 80; i++) {
    w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  }
  uint32_t a = st[0];
  uint32_t b = st[1];
  uint32_t c = st[2];
  uint32_t d = st[3];
  uint32_t e = st[4];
  for (int i = 0; i < 80; i++) {
    uint32_t f = 0;
    uint32_t k = 0;
    if (i < 20) {
      f = (b & c) | (~b & d);
      k = 0x5a827999u;
    } else if (i < 40) {
      f = b ^ c ^ d;
      k = 0x6ed9eba1u;
    } else if (i < 60) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8f1bbcdcu;
    } else {
      f = b ^ c ^ d;
      k = 0xca62c1d6u;
    }
    uint32_t t = rotl32(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotl32(b, 30);
    b = a;
    a = t;
  }
  st[0] += a;
  st[1] += b;
  st[2] += c;
  st[3] += d;
  st[4] += e;
}

inline void sha1_init(Sha1* h) {
  h->s[0] = 0x67452301u;
  h->s[1] = 0xefcdab89u;
  h->s[2] = 0x98badcfeu;
  h->s[3] = 0x10325476u;
  h->s[4] = 0xc3d2e1f0u;
  h->bytes = 0;
  h->n = 0;
}

inline void sha1_update(Sha1* h, const uint8_t* p, size_t n) {
  h->bytes += n;
  while (n > 0) {
    int room = 64 - h->n;
    size_t take = n < static_cast<size_t>(room) ? n : static_cast<size_t>(room);
    std::memcpy(h->buf + h->n, p, take);
    h->n += static_cast<int>(take);
    p += take;
    n -= take;
    if (h->n == 64) {
      sha1_block(h->s, h->buf);
      h->n = 0;
    }
  }
}

inline void sha1_pad(Sha1* h) {
  uint64_t bits = h->bytes << 3;
  uint8_t pad = 0x80;
  sha1_update(h, &pad, 1);
  pad = 0;
  while (h->n != 56) {
    sha1_update(h, &pad, 1);
  }
  uint8_t lenb[8];
  store_be64(lenb, bits);
  sha1_update(h, lenb, 8);
}

inline void sha1_final(Sha1* h, uint8_t out[20]) {
  sha1_pad(h);
  for (int i = 0; i < 5; i++) {
    store_be32(out + i * 4, h->s[i]);
  }
}

struct Sha256 {
  uint32_t s[8];
  uint64_t bytes;
  uint8_t buf[64];
  int n;
  bool trunc224;
};

inline void sha256_block(uint32_t st[8], const uint8_t block[64]) {
  static constexpr uint32_t kK[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t w[64];
  for (int i = 0; i < 16; i++) {
    w[i] = load_be32(block + i * 4);
  }
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
  uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = h + S1 + ch + kK[i] + w[i];
    uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  st[0] += a;
  st[1] += b;
  st[2] += c;
  st[3] += d;
  st[4] += e;
  st[5] += f;
  st[6] += g;
  st[7] += h;
}

inline void sha256_init(Sha256* h, bool trunc224) {
  h->trunc224 = trunc224;
  h->bytes = 0;
  h->n = 0;
  if (trunc224) {
    h->s[0] = 0xc1059ed8u;
    h->s[1] = 0x367cd507u;
    h->s[2] = 0x3070dd17u;
    h->s[3] = 0xf70e5939u;
    h->s[4] = 0xffc00b31u;
    h->s[5] = 0x68581511u;
    h->s[6] = 0x64f98fa7u;
    h->s[7] = 0xbefa4fa4u;
  } else {
    h->s[0] = 0x6a09e667u;
    h->s[1] = 0xbb67ae85u;
    h->s[2] = 0x3c6ef372u;
    h->s[3] = 0xa54ff53au;
    h->s[4] = 0x510e527fu;
    h->s[5] = 0x9b05688cu;
    h->s[6] = 0x1f83d9abu;
    h->s[7] = 0x5be0cd19u;
  }
}

inline void sha256_update(Sha256* h, const uint8_t* p, size_t n) {
  h->bytes += n;
  while (n > 0) {
    int room = 64 - h->n;
    size_t take = n < static_cast<size_t>(room) ? n : static_cast<size_t>(room);
    std::memcpy(h->buf + h->n, p, take);
    h->n += static_cast<int>(take);
    p += take;
    n -= take;
    if (h->n == 64) {
      sha256_block(h->s, h->buf);
      h->n = 0;
    }
  }
}

inline int sha256_final(Sha256* h, uint8_t* out) {
  uint64_t bits = h->bytes << 3;
  uint8_t pad = 0x80;
  sha256_update(h, &pad, 1);
  pad = 0;
  while (h->n != 56) {
    sha256_update(h, &pad, 1);
  }
  uint8_t lenb[8];
  store_be64(lenb, bits);
  sha256_update(h, lenb, 8);
  int words = h->trunc224 ? 7 : 8;
  for (int i = 0; i < words; i++) {
    store_be32(out + i * 4, h->s[i]);
  }
  return words * 4;
}

struct Sha512 {
  uint64_t s[8];
  uint64_t bytes_lo;
  uint64_t bytes_hi;
  uint8_t buf[128];
  int n;
  int out_bytes;
};

inline void sha512_block(uint64_t st[8], const uint8_t block[128]) {
  static constexpr uint64_t kK[80] = {
      0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
      0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
      0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
      0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
      0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
      0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
      0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
      0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
      0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
      0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
      0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
      0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
      0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
      0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
      0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
      0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
      0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
      0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
      0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
      0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull};
  uint64_t w[80];
  for (int i = 0; i < 16; i++) {
    w[i] = load_be64(block + i * 8);
  }
  for (int i = 16; i < 80; i++) {
    uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
    uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint64_t a = st[0], b = st[1], c = st[2], d = st[3];
  uint64_t e = st[4], f = st[5], g = st[6], h = st[7];
  for (int i = 0; i < 80; i++) {
    uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
    uint64_t ch = (e & f) ^ (~e & g);
    uint64_t t1 = h + S1 + ch + kK[i] + w[i];
    uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
    uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint64_t t2 = S0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  st[0] += a;
  st[1] += b;
  st[2] += c;
  st[3] += d;
  st[4] += e;
  st[5] += f;
  st[6] += g;
  st[7] += h;
}

inline void sha512_init(Sha512* h, int bits) {
  h->bytes_lo = 0;
  h->bytes_hi = 0;
  h->n = 0;
  h->out_bytes = bits / 8;
  if (bits == 384) {
    h->s[0] = 0xcbbb9d5dc1059ed8ull;
    h->s[1] = 0x629a292a367cd507ull;
    h->s[2] = 0x9159015a3070dd17ull;
    h->s[3] = 0x152fecd8f70e5939ull;
    h->s[4] = 0x67332667ffc00b31ull;
    h->s[5] = 0x8eb44a8768581511ull;
    h->s[6] = 0xdb0c2e0d64f98fa7ull;
    h->s[7] = 0x47b5481dbefa4fa4ull;
  } else {
    h->s[0] = 0x6a09e667f3bcc908ull;
    h->s[1] = 0xbb67ae8584caa73bull;
    h->s[2] = 0x3c6ef372fe94f82bull;
    h->s[3] = 0xa54ff53a5f1d36f1ull;
    h->s[4] = 0x510e527fade682d1ull;
    h->s[5] = 0x9b05688c2b3e6c1full;
    h->s[6] = 0x1f83d9abfb41bd6bull;
    h->s[7] = 0x5be0cd19137e2179ull;
  }
}

inline void sha512_add_bytes(Sha512* h, size_t n) {
  uint64_t sum = h->bytes_lo + n;
  if (sum < h->bytes_lo) {
    h->bytes_hi++;
  }
  h->bytes_lo = sum;
}

inline void sha512_update(Sha512* h, const uint8_t* p, size_t n) {
  sha512_add_bytes(h, n);
  while (n > 0) {
    int room = 128 - h->n;
    size_t take = n < static_cast<size_t>(room) ? n : static_cast<size_t>(room);
    std::memcpy(h->buf + h->n, p, take);
    h->n += static_cast<int>(take);
    p += take;
    n -= take;
    if (h->n == 128) {
      sha512_block(h->s, h->buf);
      h->n = 0;
    }
  }
}

inline int sha512_final(Sha512* h, uint8_t* out) {
  uint64_t bits_hi = (h->bytes_hi << 3) | (h->bytes_lo >> 61);
  uint64_t bits_lo = h->bytes_lo << 3;
  uint8_t pad = 0x80;
  sha512_update(h, &pad, 1);
  /* update counted the padding bytes; the length field is the message only.
   * Subtract them back before storing the length. The pad is already in buf. */
  pad = 0;
  while (h->n != 112) {
    sha512_update(h, &pad, 1);
  }
  /* bits_hi/bits_lo were captured before padding, so the length field is the
   * message size. Write it directly; do not feed it through sha512_update. */
  uint8_t lenb[16];
  store_be64(lenb, bits_hi);
  store_be64(lenb + 8, bits_lo);
  std::memcpy(h->buf + h->n, lenb, 16);
  sha512_block(h->s, h->buf);
  h->n = 0;
  int n = h->out_bytes;
  for (int i = 0; i < n; i++) {
    int word = i / 8;
    int shift = (7 - (i % 8)) * 8;
    out[i] = static_cast<uint8_t>(h->s[word] >> shift);
  }
  return n;
}

enum class Alg { Md5, Sha1, Sha224, Sha256, Sha384, Sha512 };

inline int digest_len(Alg alg) {
  switch (alg) {
    case Alg::Md5:
      return 16;
    case Alg::Sha1:
      return 20;
    case Alg::Sha224:
      return 28;
    case Alg::Sha256:
      return 32;
    case Alg::Sha384:
      return 48;
    case Alg::Sha512:
      return 64;
  }
  return 0;
}

struct Digester {
  Alg alg = Alg::Md5;
  Md5 md5{};
  Sha1 sha1{};
  Sha256 sha256{};
  Sha512 sha512{};

  void init(Alg a) {
    alg = a;
    if (a == Alg::Md5) {
      md5_init(&md5);
    } else if (a == Alg::Sha1) {
      sha1_init(&sha1);
    } else if (a == Alg::Sha224 || a == Alg::Sha256) {
      sha256_init(&sha256, a == Alg::Sha224);
    } else {
      sha512_init(&sha512, a == Alg::Sha384 ? 384 : 512);
    }
  }

  void update(const uint8_t* p, size_t n) {
    if (alg == Alg::Md5) {
      md5_update(&md5, p, n);
    } else if (alg == Alg::Sha1) {
      sha1_update(&sha1, p, n);
    } else if (alg == Alg::Sha224 || alg == Alg::Sha256) {
      sha256_update(&sha256, p, n);
    } else {
      sha512_update(&sha512, p, n);
    }
  }

  int final(uint8_t* out) {
    if (alg == Alg::Md5) {
      md5_final(&md5, out);
      return 16;
    }
    if (alg == Alg::Sha1) {
      sha1_final(&sha1, out);
      return 20;
    }
    if (alg == Alg::Sha224 || alg == Alg::Sha256) {
      return sha256_final(&sha256, out);
    }
    return sha512_final(&sha512, out);
  }
};

}  // namespace hash
