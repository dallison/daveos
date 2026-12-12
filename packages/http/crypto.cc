#include "crypto.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <cstdio>
#include <vector>

#if defined(__APPLE__)
#include <sys/random.h>
#else
#include <syscall.h>
#endif

namespace {

constexpr uint32_t kShaK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr uint32_t kShaIv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

uint32_t load_be32(const uint8_t* p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

void store_be32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

void store_be64(uint8_t* p, uint64_t v) {
  for (int i = 7; i >= 0; --i) {
    p[i] = (uint8_t)v;
    v >>= 8;
  }
}

struct Sha256 {
  uint32_t h[8];
  uint8_t block[64];
  size_t n = 0;
  uint64_t bits = 0;
};

void sha_block(Sha256& s, const uint8_t block[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) w[i] = load_be32(block + 4 * i);
  for (int i = 16; i < 64; ++i) {
    uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = s.h[0], b = s.h[1], c = s.h[2], d = s.h[3];
  uint32_t e = s.h[4], f = s.h[5], g = s.h[6], h = s.h[7];
  for (int i = 0; i < 64; ++i) {
    uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = h + S1 + ch + kShaK[i] + w[i];
    uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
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
  s.h[0] += a;
  s.h[1] += b;
  s.h[2] += c;
  s.h[3] += d;
  s.h[4] += e;
  s.h[5] += f;
  s.h[6] += g;
  s.h[7] += h;
}

void sha_init(Sha256& s) {
  memcpy(s.h, kShaIv, sizeof(kShaIv));
  s.n = 0;
  s.bits = 0;
}

void sha_update(Sha256& s, const uint8_t* p, size_t n) {
  s.bits += (uint64_t)n * 8;
  while (n) {
    size_t take = 64 - s.n;
    if (take > n) take = n;
    memcpy(s.block + s.n, p, take);
    s.n += take;
    p += take;
    n -= take;
    if (s.n == 64) {
      sha_block(s, s.block);
      s.n = 0;
    }
  }
}

void sha_final(Sha256& s, uint8_t out[32]) {
  uint64_t bits = s.bits;
  s.block[s.n++] = 0x80;
  if (s.n > 56) {
    while (s.n < 64) s.block[s.n++] = 0;
    sha_block(s, s.block);
    s.n = 0;
  }
  while (s.n < 56) s.block[s.n++] = 0;
  store_be64(s.block + 56, bits);
  sha_block(s, s.block);
  for (int i = 0; i < 8; ++i) store_be32(out + 4 * i, s.h[i]);
}

bool mem_eq(const uint8_t* a, const uint8_t* b, size_t n) {
  uint8_t d = 0;
  for (size_t i = 0; i < n; ++i) d |= (uint8_t)(a[i] ^ b[i]);
  return d == 0;
}

/* Little-endian base-2^32 integer. n == 0 is zero. */
struct Bn {
  static constexpr int kCap = 288;
  uint32_t d[kCap]{};
  int n = 0;
};

void bn_norm(Bn& a) {
  while (a.n > 0 && a.d[a.n - 1] == 0) a.n--;
}

void bn_set_u32(Bn& a, uint32_t v) {
  a = Bn();
  if (v) {
    a.d[0] = v;
    a.n = 1;
  }
}

void bn_from_be(Bn& a, const uint8_t* p, size_t n) {
  a = Bn();
  if (n == 0) return;
  int limbs = (int)((n + 3) / 4);
  if (limbs > Bn::kCap) return;
  a.n = limbs;
  for (size_t i = 0; i < n; ++i) {
    size_t from_end = n - 1 - i;
    int limb = (int)(from_end / 4);
    int shift = (int)((from_end % 4) * 8);
    a.d[limb] |= (uint32_t)p[i] << shift;
  }
  bn_norm(a);
}

void bn_to_be(const Bn& a, uint8_t* p, size_t n) {
  memset(p, 0, n);
  for (size_t i = 0; i < n; ++i) {
    size_t from_end = n - 1 - i;
    int limb = (int)(from_end / 4);
    int shift = (int)((from_end % 4) * 8);
    if (limb < a.n) p[i] = (uint8_t)(a.d[limb] >> shift);
  }
}

int bn_cmp(const Bn& a, const Bn& b) {
  if (a.n != b.n) return a.n < b.n ? -1 : 1;
  for (int i = a.n - 1; i >= 0; --i) {
    if (a.d[i] != b.d[i]) return a.d[i] < b.d[i] ? -1 : 1;
  }
  return 0;
}

bool bn_is_zero(const Bn& a) { return a.n == 0; }

int bn_bitlen(const Bn& a) {
  if (a.n == 0) return 0;
  uint32_t top = a.d[a.n - 1];
  int bits = (a.n - 1) * 32;
  while (top) {
    bits++;
    top >>= 1;
  }
  return bits;
}

bool bn_bit(const Bn& a, int i) {
  int limb = i / 32;
  if (limb < 0 || limb >= a.n) return false;
  return ((a.d[limb] >> (i % 32)) & 1u) != 0;
}

void bn_add(Bn& r, const Bn& a, const Bn& b) {
  Bn t;
  int n = a.n > b.n ? a.n : b.n;
  uint64_t c = 0;
  for (int i = 0; i < n; ++i) {
    uint64_t v = c;
    if (i < a.n) v += a.d[i];
    if (i < b.n) v += b.d[i];
    t.d[i] = (uint32_t)v;
    c = v >> 32;
  }
  if (c) {
    if (n >= Bn::kCap) {
      r = Bn();
      return;
    }
    t.d[n++] = (uint32_t)c;
  }
  t.n = n;
  bn_norm(t);
  r = t;
}

void bn_sub(Bn& r, const Bn& a, const Bn& b) {
  Bn t;
  int64_t borrow = 0;
  for (int i = 0; i < a.n; ++i) {
    int64_t bi = i < b.n ? b.d[i] : 0;
    int64_t v = (int64_t)a.d[i] - bi - borrow;
    if (v < 0) {
      v += (int64_t)1 << 32;
      borrow = 1;
    } else {
      borrow = 0;
    }
    t.d[i] = (uint32_t)v;
  }
  t.n = a.n;
  bn_norm(t);
  r = t;
}

void bn_mul(Bn& r, const Bn& a, const Bn& b) {
  if (a.n == 0 || b.n == 0 || a.n + b.n > Bn::kCap) {
    r = Bn();
    return;
  }
  uint32_t tmp[Bn::kCap];
  memset(tmp, 0, sizeof(tmp));
  for (int i = 0; i < a.n; ++i) {
    uint64_t carry = 0;
    for (int j = 0; j < b.n; ++j) {
      uint64_t cur = (uint64_t)tmp[i + j] + (uint64_t)a.d[i] * b.d[j] + carry;
      tmp[i + j] = (uint32_t)cur;
      carry = cur >> 32;
    }
    tmp[i + b.n] = (uint32_t)carry;
  }
  Bn t;
  t.n = a.n + b.n;
  memcpy(t.d, tmp, (size_t)t.n * sizeof(uint32_t));
  bn_norm(t);
  r = t;
}

void bn_shl(Bn& r, const Bn& a, int bits) {
  if (bits <= 0 || a.n == 0) {
    r = a;
    return;
  }
  int words = bits / 32;
  int rem = bits % 32;
  if (a.n + words + 1 >= Bn::kCap) {
    r = Bn();
    return;
  }
  Bn t;
  for (int i = 0; i < a.n; ++i) {
    uint64_t v = (uint64_t)a.d[i] << rem;
    t.d[i + words] |= (uint32_t)v;
    if (rem) t.d[i + words + 1] |= (uint32_t)(v >> 32);
  }
  t.n = a.n + words + (rem ? 1 : 0);
  bn_norm(t);
  r = t;
}

void bn_shr1(Bn& a) {
  uint32_t carry = 0;
  for (int i = a.n - 1; i >= 0; --i) {
    uint32_t next = a.d[i] & 1u;
    a.d[i] = (a.d[i] >> 1) | (carry << 31);
    carry = next;
  }
  bn_norm(a);
}

void bn_mod(Bn& r, const Bn& a, const Bn& m) {
  Bn x = a;
  bn_norm(x);
  if (bn_is_zero(m) || bn_cmp(x, m) < 0) {
    r = x;
    return;
  }
  int shift = bn_bitlen(x) - bn_bitlen(m);
  Bn t;
  bn_shl(t, m, shift);
  for (int i = 0; i <= shift; ++i) {
    if (bn_cmp(x, t) >= 0) bn_sub(x, x, t);
    if (i != shift) bn_shr1(t);
  }
  bn_norm(x);
  r = x;
}

void bn_modadd(Bn& r, const Bn& a, const Bn& b, const Bn& m) {
  Bn s;
  bn_add(s, a, b);
  bn_mod(r, s, m);
}

void bn_modsub(Bn& r, const Bn& a, const Bn& b, const Bn& m) {
  Bn aa, bb;
  bn_mod(aa, a, m);
  bn_mod(bb, b, m);
  if (bn_cmp(aa, bb) >= 0) {
    bn_sub(r, aa, bb);
  } else {
    Bn d;
    bn_sub(d, bb, aa);
    bn_sub(r, m, d);
  }
}

void bn_modmul(Bn& r, const Bn& a, const Bn& b, const Bn& m) {
  Bn p;
  bn_mul(p, a, b);
  bn_mod(r, p, m);
}

void bn_modexp(Bn& r, const Bn& base, const Bn& exp, const Bn& m) {
  Bn result;
  bn_set_u32(result, 1);
  Bn b;
  bn_mod(b, base, m);
  int bits = bn_bitlen(exp);
  for (int i = bits - 1; i >= 0; --i) {
    Bn sq;
    bn_modmul(sq, result, result, m);
    result = sq;
    if (bn_bit(exp, i)) {
      Bn p;
      bn_modmul(p, result, b, m);
      result = p;
    }
  }
  r = result;
}

void bn_modinv(Bn& r, const Bn& a, const Bn& prime) {
  Bn two, e;
  bn_set_u32(two, 2);
  bn_sub(e, prime, two);
  bn_modexp(r, a, e, prime);
}

struct Curve {
  Bn p, n, b, gx, gy;
};

const uint8_t kP256P[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
const uint8_t kP256N[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17,
    0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51};
const uint8_t kP256B[32] = {
    0x5a, 0xc6, 0x35, 0xd8, 0xaa, 0x3a, 0x93, 0xe7, 0xb3, 0xeb, 0xbd,
    0x55, 0x76, 0x98, 0x86, 0xbc, 0x65, 0x1d, 0x06, 0xb0, 0xcc, 0x53,
    0xb0, 0xf6, 0x3b, 0xce, 0x3c, 0x3e, 0x27, 0xd2, 0x60, 0x4b};
const uint8_t kP256Gx[32] = {
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47, 0xf8, 0xbc, 0xe6,
    0xe5, 0x63, 0xa4, 0x40, 0xf2, 0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb,
    0x33, 0xa0, 0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96};
const uint8_t kP256Gy[32] = {
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b, 0x8e, 0xe7, 0xeb,
    0x4a, 0x7c, 0x0f, 0x9e, 0x16, 0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31,
    0x5e, 0xce, 0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5};

void load_curve(Curve& c) {
  bn_from_be(c.p, kP256P, 32);
  bn_from_be(c.n, kP256N, 32);
  bn_from_be(c.b, kP256B, 32);
  bn_from_be(c.gx, kP256Gx, 32);
  bn_from_be(c.gy, kP256Gy, 32);
}

struct Pt {
  Bn x, y;
  bool inf = true;
};

bool on_curve(const Bn& x, const Bn& y, const Curve& c) {
  Bn y2, x2, x3, three, threex, rhs;
  bn_modmul(y2, y, y, c.p);
  bn_modmul(x2, x, x, c.p);
  bn_modmul(x3, x2, x, c.p);
  bn_set_u32(three, 3);
  bn_modmul(threex, x, three, c.p);
  bn_modsub(rhs, x3, threex, c.p);
  bn_modadd(rhs, rhs, c.b, c.p);
  return bn_cmp(y2, rhs) == 0;
}

void pt_dbl(Pt& r, const Pt& a, const Curve& c) {
  if (a.inf || bn_is_zero(a.y)) {
    r = Pt();
    return;
  }
  Bn x2, three, t, num, two, inv, s, s2, x3, dx, y3;
  bn_modmul(x2, a.x, a.x, c.p);
  bn_set_u32(three, 3);
  bn_modmul(t, x2, three, c.p);
  bn_modsub(num, t, three, c.p);
  bn_modadd(two, a.y, a.y, c.p);
  bn_modinv(inv, two, c.p);
  bn_modmul(s, num, inv, c.p);
  bn_modmul(s2, s, s, c.p);
  bn_modadd(two, a.x, a.x, c.p);
  bn_modsub(x3, s2, two, c.p);
  bn_modsub(dx, a.x, x3, c.p);
  bn_modmul(t, s, dx, c.p);
  bn_modsub(y3, t, a.y, c.p);
  r.inf = false;
  r.x = x3;
  r.y = y3;
}

void pt_add(Pt& r, const Pt& a, const Pt& b, const Curve& c) {
  if (a.inf) {
    r = b;
    return;
  }
  if (b.inf) {
    r = a;
    return;
  }
  if (bn_cmp(a.x, b.x) == 0) {
    Bn sum;
    bn_modadd(sum, a.y, b.y, c.p);
    if (bn_is_zero(sum)) {
      r = Pt();
      return;
    }
    pt_dbl(r, a, c);
    return;
  }
  Bn dy, dx, inv, s, s2, x3, t, y3;
  bn_modsub(dy, b.y, a.y, c.p);
  bn_modsub(dx, b.x, a.x, c.p);
  bn_modinv(inv, dx, c.p);
  bn_modmul(s, dy, inv, c.p);
  bn_modmul(s2, s, s, c.p);
  bn_modsub(x3, s2, a.x, c.p);
  bn_modsub(x3, x3, b.x, c.p);
  bn_modsub(t, a.x, x3, c.p);
  bn_modmul(t, s, t, c.p);
  bn_modsub(y3, t, a.y, c.p);
  r.inf = false;
  r.x = x3;
  r.y = y3;
}

/* Jacobian (X:Y:Z) with a = -3. Scalar multiplication stays here so a
 * verify does one modular inverse instead of one per addition. */
struct Jp {
  Bn X, Y, Z;
  bool inf = true;
};

void jp_from_affine(Jp& r, const Pt& p) {
  if (p.inf) {
    r = Jp();
    return;
  }
  r.inf = false;
  r.X = p.x;
  r.Y = p.y;
  bn_set_u32(r.Z, 1);
}

void jp_to_affine(Pt& r, const Jp& a, const Curve& c) {
  if (a.inf || bn_is_zero(a.Z)) {
    r = Pt();
    return;
  }
  Bn zi, zi2, zi3;
  bn_modinv(zi, a.Z, c.p);
  bn_modmul(zi2, zi, zi, c.p);
  bn_modmul(zi3, zi2, zi, c.p);
  r.inf = false;
  bn_modmul(r.x, a.X, zi2, c.p);
  bn_modmul(r.y, a.Y, zi3, c.p);
}

void jp_dbl(Jp& r, const Jp& a, const Curve& c) {
  if (a.inf || bn_is_zero(a.Y)) {
    r = Jp();
    return;
  }
  Bn delta, gamma, beta, xm, xp, t1, alpha, eight, four, t, x3, y3, z3, g2;
  bn_modmul(delta, a.Z, a.Z, c.p);
  bn_modmul(gamma, a.Y, a.Y, c.p);
  bn_modmul(beta, a.X, gamma, c.p);
  bn_modsub(xm, a.X, delta, c.p);
  bn_modadd(xp, a.X, delta, c.p);
  bn_modmul(t1, xm, xp, c.p);
  Bn three;
  bn_set_u32(three, 3);
  bn_modmul(alpha, t1, three, c.p);
  bn_modmul(x3, alpha, alpha, c.p);
  bn_set_u32(eight, 8);
  bn_modmul(t, eight, beta, c.p);
  bn_modsub(x3, x3, t, c.p);
  bn_modadd(t, a.Y, a.Z, c.p);
  bn_modmul(z3, t, t, c.p);
  bn_modsub(z3, z3, gamma, c.p);
  bn_modsub(z3, z3, delta, c.p);
  bn_set_u32(four, 4);
  bn_modmul(t, four, beta, c.p);
  bn_modsub(t, t, x3, c.p);
  bn_modmul(y3, alpha, t, c.p);
  bn_modmul(g2, gamma, gamma, c.p);
  bn_modmul(t, eight, g2, c.p);
  bn_modsub(y3, y3, t, c.p);
  r.inf = false;
  r.X = x3;
  r.Y = y3;
  r.Z = z3;
}

void jp_add_mixed(Jp& r, const Jp& a, const Pt& b, const Curve& c) {
  if (b.inf) {
    r = a;
    return;
  }
  if (a.inf) {
    jp_from_affine(r, b);
    return;
  }
  Bn z1z1, u2, s2, h, hh, i, j, rr, v, x3, y3, z3, t, four, two;
  bn_modmul(z1z1, a.Z, a.Z, c.p);
  bn_modmul(u2, b.x, z1z1, c.p);
  bn_modmul(t, a.Z, z1z1, c.p);
  bn_modmul(s2, b.y, t, c.p);
  bn_modsub(h, u2, a.X, c.p);
  bn_modsub(t, s2, a.Y, c.p);
  if (bn_is_zero(h)) {
    if (bn_is_zero(t)) {
      jp_dbl(r, a, c);
    } else {
      r = Jp();
    }
    return;
  }
  bn_modmul(hh, h, h, c.p);
  bn_set_u32(four, 4);
  bn_modmul(i, four, hh, c.p);
  bn_modmul(j, h, i, c.p);
  bn_set_u32(two, 2);
  bn_modmul(rr, two, t, c.p);
  bn_modmul(v, a.X, i, c.p);
  bn_modmul(x3, rr, rr, c.p);
  bn_modsub(x3, x3, j, c.p);
  bn_modsub(x3, x3, v, c.p);
  bn_modsub(x3, x3, v, c.p);
  bn_modsub(t, v, x3, c.p);
  bn_modmul(y3, rr, t, c.p);
  bn_modmul(t, two, a.Y, c.p);
  bn_modmul(t, t, j, c.p);
  bn_modsub(y3, y3, t, c.p);
  bn_modadd(t, a.Z, h, c.p);
  bn_modmul(z3, t, t, c.p);
  bn_modsub(z3, z3, z1z1, c.p);
  bn_modsub(z3, z3, hh, c.p);
  r.inf = false;
  r.X = x3;
  r.Y = y3;
  r.Z = z3;
}

void pt_mul(Pt& r, const Pt& p, const Bn& k, const Curve& c) {
  Jp acc;
  int bits = bn_bitlen(k);
  for (int i = bits - 1; i >= 0; --i) {
    if (!acc.inf) {
      Jp d;
      jp_dbl(d, acc, c);
      acc = d;
    }
    if (bn_bit(k, i)) {
      Jp s;
      jp_add_mixed(s, acc, p, c);
      acc = s;
    }
  }
  jp_to_affine(r, acc, c);
}

/* 16-bit limbs, value sum v[i] * 2^(16*i), reduced with 2^256 ≡ 38 (mod 2^255-19).
 * The carry adds 2^16 before shifting so the shifted quantity is non-negative
 * when a limb is greater than -2^16. */
struct Fe {
  int32_t v[16];
};

void fe_0(Fe& o) {
  for (int i = 0; i < 16; ++i) o.v[i] = 0;
}

void fe_1(Fe& o) {
  fe_0(o);
  o.v[0] = 1;
}

void fe_carry(Fe& o) {
  for (int pass = 0; pass < 5; ++pass) {
    for (int i = 0; i < 16; ++i) {
      int32_t x = o.v[i] + 65536;
      int32_t c = (int32_t)((uint32_t)x >> 16);
      int32_t cout = c - 1;
      o.v[i] = x - (c << 16);
      if (i < 15) {
        o.v[i + 1] += cout;
      } else {
        o.v[0] += 38 * cout;
      }
    }
  }
}

void fe_freeze(Fe& o) {
  fe_carry(o);
  static const int32_t kP[16] = {
      0xffed, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
      0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0x7fff};
  for (int n = 0; n < 3; ++n) {
    int32_t d[16];
    int32_t borrow = 0;
    for (int i = 0; i < 16; ++i) {
      int32_t t = o.v[i] - kP[i] - borrow;
      if (t < 0) {
        t += 65536;
        borrow = 1;
      } else {
        borrow = 0;
      }
      d[i] = t;
    }
    int32_t mask = -borrow;
    for (int i = 0; i < 16; ++i) o.v[i] = (o.v[i] & mask) | (d[i] & ~mask);
  }
}

void fe_add(Fe& o, const Fe& a, const Fe& b) {
  Fe r;
  for (int i = 0; i < 16; ++i) r.v[i] = a.v[i] + b.v[i];
  fe_carry(r);
  o = r;
}

void fe_sub(Fe& o, const Fe& a, const Fe& b) {
  Fe r;
  for (int i = 0; i < 16; ++i) r.v[i] = a.v[i] - b.v[i];
  fe_carry(r);
  o = r;
}

void fe_mul(Fe& o, const Fe& a, const Fe& b) {
  uint64_t t[31];
  for (int i = 0; i < 31; ++i) t[i] = 0;
  for (int i = 0; i < 16; ++i) {
    for (int j = 0; j < 16; ++j) {
      t[i + j] += (uint64_t)(uint32_t)a.v[i] * (uint64_t)(uint32_t)b.v[j];
    }
  }
  for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
  Fe r;
  fe_0(r);
  uint64_t c = 0;
  for (int i = 0; i < 16; ++i) {
    uint64_t v = t[i] + c;
    c = v >> 16;
    r.v[i] = (int32_t)(v & 0xffff);
  }
  uint64_t extra = c * 38;
  for (int i = 0; extra && i < 16; ++i) {
    uint64_t v = (uint64_t)r.v[i] + extra;
    r.v[i] = (int32_t)(v & 0xffff);
    extra = v >> 16;
  }
  if (extra) {
    extra *= 38;
    for (int i = 0; extra && i < 16; ++i) {
      uint64_t v = (uint64_t)r.v[i] + extra;
      r.v[i] = (int32_t)(v & 0xffff);
      extra = v >> 16;
    }
  }
  fe_carry(r);
  o = r;
}

void fe_mul_small(Fe& o, const Fe& a, uint32_t k) {
  Fe r;
  fe_0(r);
  uint64_t c = 0;
  for (int i = 0; i < 16; ++i) {
    uint64_t v = (uint64_t)(uint32_t)a.v[i] * k + c;
    c = v >> 16;
    r.v[i] = (int32_t)(v & 0xffff);
  }
  uint64_t extra = c * 38;
  for (int i = 0; extra && i < 16; ++i) {
    uint64_t v = (uint64_t)r.v[i] + extra;
    r.v[i] = (int32_t)(v & 0xffff);
    extra = v >> 16;
  }
  fe_carry(r);
  o = r;
}

void fe_inv(Fe& o, const Fe& a) {
  /* p - 2 = 2^255 - 21. */
  static const uint8_t e[32] = {
      0xeb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};
  Fe result;
  fe_1(result);
  for (int bit = 254; bit >= 0; --bit) {
    fe_mul(result, result, result);
    if ((e[bit >> 3] >> (bit & 7)) & 1) fe_mul(result, result, a);
  }
  o = result;
}

void fe_cswap(Fe& a, Fe& b, uint32_t bit) {
  uint32_t mask = 0u - bit;
  for (int i = 0; i < 16; ++i) {
    uint32_t t = mask & ((uint32_t)a.v[i] ^ (uint32_t)b.v[i]);
    a.v[i] ^= (int32_t)t;
    b.v[i] ^= (int32_t)t;
  }
}

void fe_from_bytes(Fe& o, const uint8_t in[32]) {
  uint8_t tmp[32];
  memcpy(tmp, in, 32);
  tmp[31] &= 127;
  for (int i = 0; i < 16; ++i) {
    o.v[i] = (int32_t)tmp[2 * i] | ((int32_t)tmp[2 * i + 1] << 8);
  }
}

void fe_to_bytes(uint8_t out[32], const Fe& in) {
  Fe o = in;
  fe_freeze(o);
  for (int i = 0; i < 16; ++i) {
    out[2 * i] = (uint8_t)(o.v[i] & 0xff);
    out[2 * i + 1] = (uint8_t)((o.v[i] >> 8) & 0xff);
  }
}

void x25519_raw(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
  uint8_t e[32];
  memcpy(e, scalar, 32);
  e[0] &= 248;
  e[31] &= 127;
  e[31] |= 64;
  Fe x1, x2, z2, x3, z3;
  fe_from_bytes(x1, point);
  fe_1(x2);
  fe_0(z2);
  x3 = x1;
  fe_1(z3);
  uint32_t swap = 0;
  for (int t = 254; t >= 0; --t) {
    uint32_t kt = (e[t >> 3] >> (t & 7)) & 1u;
    swap ^= kt;
    fe_cswap(x2, x3, swap);
    fe_cswap(z2, z3, swap);
    swap = kt;
    Fe A, AA, B, BB, E, C, D, DA, CB, T;
    fe_add(A, x2, z2);
    fe_mul(AA, A, A);
    fe_sub(B, x2, z2);
    fe_mul(BB, B, B);
    fe_sub(E, AA, BB);
    fe_add(C, x3, z3);
    fe_sub(D, x3, z3);
    fe_mul(DA, D, A);
    fe_mul(CB, C, B);
    fe_add(T, DA, CB);
    fe_mul(x3, T, T);
    fe_sub(T, DA, CB);
    fe_mul(T, T, T);
    fe_mul(z3, x1, T);
    fe_mul(x2, AA, BB);
    fe_mul_small(T, E, 121665);
    fe_add(T, AA, T);
    fe_mul(z2, E, T);
  }
  fe_cswap(x2, x3, swap);
  fe_cswap(z2, z3, swap);
  Fe inv, res;
  fe_inv(inv, z2);
  fe_mul(res, x2, inv);
  fe_to_bytes(out, res);
}

const uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe,
    0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4,
    0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7,
    0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3,
    0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75, 0x09,
    0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3,
    0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe,
    0x39, 0x4a, 0x4c, 0x58, 0xcf, 0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85,
    0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92,
    0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c,
    0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19,
    0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14,
    0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2,
    0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5,
    0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08, 0xba, 0x78, 0x25,
    0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86,
    0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e,
    0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf, 0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42,
    0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

uint8_t xtime(uint8_t x) {
  return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}

void aes_expand(const uint8_t key[16], uint8_t rk[176]) {
  static const uint8_t rcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10,
                                    0x20, 0x40, 0x80, 0x1b, 0x36};
  memcpy(rk, key, 16);
  int bytes = 16;
  int r = 0;
  uint8_t t[4];
  while (bytes < 176) {
    t[0] = rk[bytes - 4];
    t[1] = rk[bytes - 3];
    t[2] = rk[bytes - 2];
    t[3] = rk[bytes - 1];
    if (bytes % 16 == 0) {
      uint8_t tmp = t[0];
      t[0] = (uint8_t)(kSbox[t[1]] ^ rcon[r]);
      t[1] = kSbox[t[2]];
      t[2] = kSbox[t[3]];
      t[3] = kSbox[tmp];
      r++;
    }
    for (int i = 0; i < 4; ++i) {
      rk[bytes] = (uint8_t)(rk[bytes - 16] ^ t[i]);
      t[i] = rk[bytes];
      bytes++;
    }
  }
}

void aes_encrypt(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
  uint8_t s[16];
  memcpy(s, in, 16);
  for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
  for (int round = 1; round <= 10; ++round) {
    for (int i = 0; i < 16; ++i) s[i] = kSbox[s[i]];
    uint8_t t;
    t = s[1];
    s[1] = s[5];
    s[5] = s[9];
    s[9] = s[13];
    s[13] = t;
    t = s[2];
    s[2] = s[10];
    s[10] = t;
    t = s[6];
    s[6] = s[14];
    s[14] = t;
    t = s[15];
    s[15] = s[11];
    s[11] = s[7];
    s[7] = s[3];
    s[3] = t;
    if (round != 10) {
      for (int c = 0; c < 4; ++c) {
        uint8_t* col = s + 4 * c;
        uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        col[0] = (uint8_t)(xtime(a0) ^ (uint8_t)(xtime(a1) ^ a1) ^ a2 ^ a3);
        col[1] = (uint8_t)(a0 ^ xtime(a1) ^ (uint8_t)(xtime(a2) ^ a2) ^ a3);
        col[2] = (uint8_t)(a0 ^ a1 ^ xtime(a2) ^ (uint8_t)(xtime(a3) ^ a3));
        col[3] = (uint8_t)((uint8_t)(xtime(a0) ^ a0) ^ a1 ^ a2 ^ xtime(a3));
      }
    }
    for (int i = 0; i < 16; ++i) s[i] ^= rk[16 * round + i];
  }
  memcpy(out, s, 16);
}

void ghash_mul(uint8_t x[16], const uint8_t h[16]) {
  uint8_t z[16] = {};
  uint8_t v[16];
  memcpy(v, h, 16);
  for (int i = 0; i < 128; ++i) {
    uint8_t bit = (uint8_t)((x[i / 8] >> (7 - (i % 8))) & 1);
    uint8_t mask = (uint8_t)(-bit);
    for (int j = 0; j < 16; ++j) z[j] ^= (uint8_t)(v[j] & mask);
    uint8_t lsb = (uint8_t)(v[15] & 1);
    for (int j = 15; j > 0; --j) {
      v[j] = (uint8_t)((v[j] >> 1) | (v[j - 1] << 7));
    }
    v[0] = (uint8_t)((v[0] >> 1) ^ (0xe1 & (uint8_t)(-lsb)));
  }
  memcpy(x, z, 16);
}

void ghash_block(uint8_t y[16], const uint8_t h[16], const uint8_t block[16]) {
  for (int i = 0; i < 16; ++i) y[i] ^= block[i];
  ghash_mul(y, h);
}

void ghash_feed(uint8_t y[16], const uint8_t h[16], const uint8_t* p, size_t n) {
  size_t i = 0;
  while (i + 16 <= n) {
    ghash_block(y, h, p + i);
    i += 16;
  }
  if (i < n) {
    uint8_t block[16] = {};
    memcpy(block, p + i, n - i);
    ghash_block(y, h, block);
  }
}

void ghash(uint8_t y[16], const uint8_t h[16], const uint8_t* aad, size_t aad_len,
           const uint8_t* ct, size_t ct_len) {
  memset(y, 0, 16);
  if (aad_len) ghash_feed(y, h, aad, aad_len);
  if (ct_len) ghash_feed(y, h, ct, ct_len);
  uint8_t lenb[16] = {};
  store_be64(lenb, (uint64_t)aad_len * 8);
  store_be64(lenb + 8, (uint64_t)ct_len * 8);
  ghash_block(y, h, lenb);
}

void inc32(uint8_t b[16]) {
  for (int i = 15; i >= 12; --i) {
    if (++b[i] != 0) break;
  }
}

void ctr_xor(const uint8_t rk[176], uint8_t ctr[16], const uint8_t* in, uint8_t* out,
             size_t n) {
  size_t off = 0;
  while (off < n) {
    uint8_t ks[16];
    aes_encrypt(rk, ctr, ks);
    inc32(ctr);
    size_t take = n - off;
    if (take > 16) take = 16;
    for (size_t i = 0; i < take; ++i) out[off + i] = (uint8_t)(in[off + i] ^ ks[i]);
    off += take;
  }
}

void mgf1(uint8_t* out, size_t len, const uint8_t* seed, size_t seed_len) {
  uint32_t counter = 0;
  size_t off = 0;
  while (off < len) {
    std::vector<uint8_t> msg(seed_len + 4);
    if (seed_len) memcpy(msg.data(), seed, seed_len);
    msg[seed_len] = (uint8_t)(counter >> 24);
    msg[seed_len + 1] = (uint8_t)(counter >> 16);
    msg[seed_len + 2] = (uint8_t)(counter >> 8);
    msg[seed_len + 3] = (uint8_t)counter;
    uint8_t dig[32];
    Sha256 s;
    sha_init(s);
    sha_update(s, msg.data(), msg.size());
    sha_final(s, dig);
    size_t take = len - off;
    if (take > 32) take = 32;
    memcpy(out + off, dig, take);
    off += take;
    counter++;
  }
}

bool rsa_os2ip(const uint8_t* nbe, size_t n_len, const uint8_t* ebe, size_t e_len,
               const uint8_t* sig, size_t sig_len, std::vector<uint8_t>* em) {
  if (n_len == 0 || n_len > 512 || e_len == 0 || e_len > 8 || sig_len == 0 ||
      sig_len > 512) {
    return false;
  }
  Bn n, e, s, m;
  bn_from_be(n, nbe, n_len);
  bn_from_be(e, ebe, e_len);
  bn_from_be(s, sig, sig_len);
  if (bn_is_zero(n) || bn_cmp(e, Bn()) <= 0) return false;
  Bn one;
  bn_set_u32(one, 1);
  if (bn_cmp(e, one) <= 0) return false;
  if (bn_is_zero(s) || bn_cmp(s, n) >= 0) return false;
  bn_modexp(m, s, e, n);
  size_t k = ((size_t)bn_bitlen(n) + 7) / 8;
  em->assign(k, 0);
  bn_to_be(m, em->data(), k);
  return true;
}

const uint8_t kDigestInfo[19] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                 0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};

bool pkcs1_emsa(const uint8_t* em, size_t k, const uint8_t hash[32]) {
  if (k < sizeof(kDigestInfo) + 32 + 11) return false;
  if (em[0] != 0x00 || em[1] != 0x01) return false;
  size_t i = 2;
  while (i < k && em[i] == 0xff) i++;
  if (i < 10 || i >= k || em[i] != 0x00) return false;
  i++;
  if (k - i != sizeof(kDigestInfo) + 32) return false;
  if (memcmp(em + i, kDigestInfo, sizeof(kDigestInfo)) != 0) return false;
  return mem_eq(em + i + sizeof(kDigestInfo), hash, 32);
}

bool pss_emsa(const uint8_t* em, size_t em_len, const Bn& n, const uint8_t hash[32]) {
  const size_t hlen = 32;
  const size_t slen = 32;
  if (em_len < hlen + slen + 2 || em[em_len - 1] != 0xbc) return false;
  size_t db_len = em_len - hlen - 1;
  const uint8_t* H = em + db_len;
  int extra = (int)(8 * em_len) - (bn_bitlen(n) - 1);
  if (extra < 0 || extra >= 8) return false;
  if (extra > 0 && (em[0] & (uint8_t)(0xff << (8 - extra)))) return false;
  std::vector<uint8_t> mask(db_len);
  std::vector<uint8_t> db(db_len);
  mgf1(mask.data(), db_len, H, hlen);
  for (size_t i = 0; i < db_len; ++i) db[i] = (uint8_t)(em[i] ^ mask[i]);
  if (extra > 0) db[0] = (uint8_t)(db[0] & (uint8_t)(0xff >> extra));
  size_t pad = em_len - hlen - slen - 2;
  for (size_t i = 0; i < pad; ++i) {
    if (db[i] != 0) return false;
  }
  if (db[pad] != 0x01) return false;
  uint8_t mp[8 + 32 + 32];
  memset(mp, 0, 8);
  memcpy(mp + 8, hash, 32);
  memcpy(mp + 40, db.data() + pad + 1, slen);
  uint8_t hp[32];
  Sha256 s;
  sha_init(s);
  sha_update(s, mp, sizeof(mp));
  sha_final(s, hp);
  return mem_eq(hp, H, 32);
}

int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool hex_eq(const uint8_t* p, size_t n, const char* hex) {
  for (size_t i = 0; i < n; ++i) {
    int hi = hex_nibble(hex[i * 2]);
    int lo = hex_nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    if (p[i] != (uint8_t)((hi << 4) | lo)) return false;
  }
  return hex[n * 2] == 0;
}

bool hex_decode(std::vector<uint8_t>* out, const char* hex) {
  size_t n = strlen(hex);
  if (n % 2) return false;
  out->resize(n / 2);
  for (size_t i = 0; i < out->size(); ++i) {
    int hi = hex_nibble(hex[i * 2]);
    int lo = hex_nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    (*out)[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

const char* test_sha() {
  uint8_t out[32];
  Sha256 s;
  sha_init(s);
  sha_final(s, out);
  if (!hex_eq(out, 32, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")) {
    return "sha256 empty";
  }
  const uint8_t abc[] = {'a', 'b', 'c'};
  sha_init(s);
  sha_update(s, abc, 3);
  sha_final(s, out);
  if (!hex_eq(out, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")) {
    return "sha256 abc";
  }
  uint8_t key[20];
  memset(key, 0x0b, sizeof(key));
  const uint8_t msg[] = {'H', 'i', ' ', 'T', 'h', 'e', 'r', 'e'};
  uint8_t mac[32];
  uint8_t kpad[64] = {};
  memcpy(kpad, key, 20);
  uint8_t ipad[64], opad[64];
  for (int i = 0; i < 64; ++i) {
    ipad[i] = (uint8_t)(kpad[i] ^ 0x36);
    opad[i] = (uint8_t)(kpad[i] ^ 0x5c);
  }
  sha_init(s);
  sha_update(s, ipad, 64);
  sha_update(s, msg, sizeof(msg));
  sha_final(s, mac);
  sha_init(s);
  sha_update(s, opad, 64);
  sha_update(s, mac, 32);
  sha_final(s, mac);
  if (!hex_eq(mac, 32, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7")) {
    return "hmac sha256";
  }
  return nullptr;
}

const char* test_aes_gcm() {
  uint8_t key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                     0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
  uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                    0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
  uint8_t rk[176];
  aes_expand(key, rk);
  uint8_t ct[16];
  aes_encrypt(rk, pt, ct);
  if (!hex_eq(ct, 16, "69c4e0d86a7b0430d8cdb78070b4c55a")) return "aes-128";

  uint8_t zkey[16] = {};
  uint8_t ziv[12] = {};
  uint8_t tag[16];
  aes_expand(zkey, rk);
  uint8_t h[16] = {};
  uint8_t zero[16] = {};
  aes_encrypt(rk, zero, h);
  uint8_t y[16];
  ghash(y, h, nullptr, 0, nullptr, 0);
  uint8_t j0[16] = {};
  j0[15] = 1;
  uint8_t s[16];
  aes_encrypt(rk, j0, s);
  for (int i = 0; i < 16; ++i) tag[i] = (uint8_t)(y[i] ^ s[i]);
  if (!hex_eq(tag, 16, "58e2fccefa7e3061367f1d57a4e7455a")) return "gcm empty";

  const uint8_t hello[] = {'h', 'e', 'l', 'l', 'o'};
  uint8_t hello_ct[5];
  uint8_t ctr[16];
  memcpy(ctr, j0, 16);
  inc32(ctr);
  ctr_xor(rk, ctr, hello, hello_ct, 5);
  ghash(y, h, nullptr, 0, hello_ct, 5);
  for (int i = 0; i < 16; ++i) tag[i] = (uint8_t)(y[i] ^ s[i]);
  if (!hex_eq(hello_ct, 5, "6bedb6a20f") ||
      !hex_eq(tag, 16, "fc05f3475d29034caa1cc8fa3628c39f")) {
    return "gcm hello";
  }
  return nullptr;
}

const char* test_x25519() {
  uint8_t scalar[32], point[32], out[32];
  std::vector<uint8_t> raw;
  if (!hex_decode(&raw,
                  "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a") ||
      raw.size() != 32) {
    return "x25519 decode";
  }
  memcpy(scalar, raw.data(), 32);
  memset(point, 0, 32);
  point[0] = 9;
  x25519_raw(out, scalar, point);
  if (!hex_eq(out, 32, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a")) {
    return "x25519 base";
  }
  if (!hex_decode(&raw,
                  "a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4")) {
    return "x25519 decode 2";
  }
  memcpy(scalar, raw.data(), 32);
  if (!hex_decode(&raw,
                  "e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c")) {
    return "x25519 decode 3";
  }
  memcpy(point, raw.data(), 32);
  x25519_raw(out, scalar, point);
  if (!hex_eq(out, 32, "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552")) {
    return "x25519 rfc";
  }
  return nullptr;
}

bool bn_eq_hex(const Bn& a, const char* hex) {
  std::vector<uint8_t> raw;
  if (!hex_decode(&raw, hex)) return false;
  uint8_t got[64];
  if (raw.size() > sizeof(got)) return false;
  bn_to_be(a, got, raw.size());
  return mem_eq(got, raw.data(), raw.size());
}

const char* test_p256() {
  Curve c;
  load_curve(c);
  Pt g;
  g.inf = false;
  g.x = c.gx;
  g.y = c.gy;
  Bn two;
  bn_set_u32(two, 2);
  Pt r;
  pt_mul(r, g, two, c);
  if (r.inf ||
      !bn_eq_hex(r.x, "7cf27b188d034f7e8a52380304b51ac3c08969e277f21b35a60b48fc47669978") ||
      !bn_eq_hex(r.y, "07775510db8ed040293d9ac69f7430dbba7dade63ce982299e04b79d227873d1")) {
    return "p256 2G";
  }
  Bn d;
  std::vector<uint8_t> raw;
  hex_decode(&raw, "c477f9f65c22cce20657faa5b2d1d8122336f851a508a1ed04e479c34985bf96");
  bn_from_be(d, raw.data(), raw.size());
  pt_mul(r, g, d, c);
  if (r.inf ||
      !bn_eq_hex(r.x, "b7e08afdfe94bad3f1dc8c734798ba1c62b3a0ad1e9ea2a38201cd0889bc7a19") ||
      !bn_eq_hex(r.y, "3603f747959dbf7a4bb226e41928729063adc7ae43529e61b563bbc606cc5e09")) {
    return "p256 dG";
  }
  return nullptr;
}

}  // namespace

namespace crypto {

void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
  Sha256 s;
  sha_init(s);
  if (len) sha_update(s, data, len);
  sha_final(s, out);
}

void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* data, size_t data_len,
                 uint8_t out[32]) {
  uint8_t k[64] = {};
  if (key_len > 64) {
    sha256(key, key_len, k);
  } else if (key_len) {
    memcpy(k, key, key_len);
  }
  uint8_t ipad[64], opad[64];
  for (int i = 0; i < 64; ++i) {
    ipad[i] = (uint8_t)(k[i] ^ 0x36);
    opad[i] = (uint8_t)(k[i] ^ 0x5c);
  }
  Sha256 s;
  sha_init(s);
  sha_update(s, ipad, 64);
  if (data_len) sha_update(s, data, data_len);
  uint8_t inner[32];
  sha_final(s, inner);
  sha_init(s);
  sha_update(s, opad, 64);
  sha_update(s, inner, 32);
  sha_final(s, out);
}

void hkdf_extract(const uint8_t* salt, size_t salt_len, const uint8_t* ikm, size_t ikm_len,
                  uint8_t prk[32]) {
  uint8_t zeros[32] = {};
  if (salt_len == 0) {
    hmac_sha256(zeros, 32, ikm, ikm_len, prk);
  } else {
    hmac_sha256(salt, salt_len, ikm, ikm_len, prk);
  }
}

void hkdf_expand(const uint8_t* prk, size_t prk_len, const uint8_t* info, size_t info_len,
                 uint8_t* out, size_t out_len) {
  uint8_t t[32];
  size_t tlen = 0;
  size_t off = 0;
  uint8_t counter = 1;
  while (off < out_len) {
    std::vector<uint8_t> msg;
    msg.insert(msg.end(), t, t + tlen);
    if (info_len) msg.insert(msg.end(), info, info + info_len);
    msg.push_back(counter);
    hmac_sha256(prk, prk_len, msg.data(), msg.size(), t);
    tlen = 32;
    size_t take = out_len - off;
    if (take > 32) take = 32;
    memcpy(out + off, t, take);
    off += take;
    counter++;
    if (counter == 0) break;
  }
}

void aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
  uint8_t rk[176];
  aes_expand(key, rk);
  aes_encrypt(rk, in, out);
}

bool aes128_gcm_encrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t* aad,
                        size_t aad_len, const uint8_t* pt, size_t pt_len, uint8_t* ct,
                        uint8_t tag[16]) {
  uint8_t rk[176];
  aes_expand(key, rk);
  uint8_t h[16] = {};
  uint8_t zero[16] = {};
  aes_encrypt(rk, zero, h);
  uint8_t j0[16] = {};
  memcpy(j0, nonce, 12);
  j0[15] = 1;
  uint8_t ctr[16];
  memcpy(ctr, j0, 16);
  inc32(ctr);
  if (pt_len) ctr_xor(rk, ctr, pt, ct, pt_len);
  uint8_t y[16];
  ghash(y, h, aad, aad_len, ct, pt_len);
  uint8_t s[16];
  aes_encrypt(rk, j0, s);
  for (int i = 0; i < 16; ++i) tag[i] = (uint8_t)(y[i] ^ s[i]);
  return true;
}

bool aes128_gcm_decrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t* aad,
                        size_t aad_len, const uint8_t* ct, size_t ct_len, const uint8_t tag[16],
                        uint8_t* pt) {
  uint8_t rk[176];
  aes_expand(key, rk);
  uint8_t h[16] = {};
  uint8_t zero[16] = {};
  aes_encrypt(rk, zero, h);
  uint8_t y[16];
  ghash(y, h, aad, aad_len, ct, ct_len);
  uint8_t j0[16] = {};
  memcpy(j0, nonce, 12);
  j0[15] = 1;
  uint8_t s[16];
  aes_encrypt(rk, j0, s);
  uint8_t expect[16];
  for (int i = 0; i < 16; ++i) expect[i] = (uint8_t)(y[i] ^ s[i]);
  if (!mem_eq(expect, tag, 16)) return false;
  uint8_t ctr[16];
  memcpy(ctr, j0, 16);
  inc32(ctr);
  if (ct_len) ctr_xor(rk, ctr, ct, pt, ct_len);
  return true;
}

void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
  x25519_raw(out, scalar, point);
}

void x25519_base(uint8_t out[32], const uint8_t scalar[32]) {
  uint8_t base[32] = {};
  base[0] = 9;
  x25519_raw(out, scalar, base);
}

bool p256_ecdsa_verify(const uint8_t pub_x[32], const uint8_t pub_y[32], const uint8_t hash[32],
                       const uint8_t r[32], const uint8_t s[32]) {
  Curve c;
  load_curve(c);
  Bn x, y, rr, ss, h;
  bn_from_be(x, pub_x, 32);
  bn_from_be(y, pub_y, 32);
  bn_from_be(rr, r, 32);
  bn_from_be(ss, s, 32);
  bn_from_be(h, hash, 32);
  if (bn_is_zero(rr) || bn_cmp(rr, c.n) >= 0) return false;
  if (bn_is_zero(ss) || bn_cmp(ss, c.n) >= 0) return false;
  if (bn_cmp(x, c.p) >= 0 || bn_cmp(y, c.p) >= 0) return false;
  if (!on_curve(x, y, c)) return false;
  Bn e, w, u1, u2;
  bn_mod(e, h, c.n);
  bn_modinv(w, ss, c.n);
  bn_modmul(u1, e, w, c.n);
  bn_modmul(u2, rr, w, c.n);
  Pt g, q, p1, p2, R;
  g.inf = false;
  g.x = c.gx;
  g.y = c.gy;
  q.inf = false;
  q.x = x;
  q.y = y;
  pt_mul(p1, g, u1, c);
  pt_mul(p2, q, u2, c);
  pt_add(R, p1, p2, c);
  if (R.inf) return false;
  Bn rx;
  bn_mod(rx, R.x, c.n);
  return bn_cmp(rx, rr) == 0;
}

bool rsa_pkcs1_sha256_verify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len,
                             const uint8_t hash[32], const uint8_t* sig, size_t sig_len) {
  std::vector<uint8_t> em;
  if (!rsa_os2ip(n, n_len, e, e_len, sig, sig_len, &em)) return false;
  return pkcs1_emsa(em.data(), em.size(), hash);
}

bool rsa_pss_sha256_verify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len,
                           const uint8_t hash[32], const uint8_t* sig, size_t sig_len) {
  Bn modulus;
  bn_from_be(modulus, n, n_len);
  std::vector<uint8_t> em;
  if (!rsa_os2ip(n, n_len, e, e_len, sig, sig_len, &em)) return false;
  return pss_emsa(em.data(), em.size(), modulus, hash);
}

bool random_bytes(uint8_t* dst, size_t n) {
#if defined(__APPLE__)
  while (n) {
    size_t chunk = n > 256 ? 256 : n;
    if (getentropy(dst, chunk) != 0) return false;
    dst += chunk;
    n -= chunk;
  }
  return true;
#else
  while (n) {
    long r = ::syscall(SYS_getrandom, dst, n, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (r == 0) return false;
    dst += r;
    n -= (size_t)r;
  }
  return true;
#endif
}

bool self_test(std::string* error) {
  const char* (*tests[])() = {test_sha, test_aes_gcm, test_x25519, test_p256};
  for (auto* fn : tests) {
    const char* fail = fn();
    if (fail) {
      if (error) *error = fail;
      return false;
    }
  }
  uint8_t hash[32];
  const uint8_t msg[] = {'d', 'a', 'v', 'e', 'o', 's', '-', 'h', 't', 't', 'p'};
  sha256(msg, sizeof(msg), hash);
  if (!hex_eq(hash, 32, "efd0e0280a9ce2a3b67bf31f59e03895f1328364cb3b631a55d1004f7deadb75")) {
    if (error) *error = "sha256 daveos-http";
    return false;
  }
  uint8_t ex[32], ey[32], er[32], es[32];
  std::vector<uint8_t> raw;
  hex_decode(&raw, "e61e9902a7291a67682bbaf2f3543133571a3650d1298d3f9aa622035d191244");
  memcpy(ex, raw.data(), 32);
  hex_decode(&raw, "a02c6f70a5ffdb6c90f9ba3ad10520cebead695244d31f64c579ad688f169cd8");
  memcpy(ey, raw.data(), 32);
  hex_decode(&raw, "4eb3e10ca0f392e677ded77d41daa8fc1ace287dd9af3f5fccc18ef2c57fa716");
  memcpy(er, raw.data(), 32);
  hex_decode(&raw, "5c971104c5e97c72197b9f2464f912a97985a9e39706dc49e3e8989f01369300");
  memcpy(es, raw.data(), 32);
  if (!p256_ecdsa_verify(ex, ey, hash, er, es)) {
    if (error) *error = "ecdsa verify";
    return false;
  }
  er[0] ^= 1;
  if (p256_ecdsa_verify(ex, ey, hash, er, es)) {
    if (error) *error = "ecdsa rejected a bad signature";
    return false;
  }

  const char* nhex =
      "a0bf16bda94ca09c6e57363b1c958bf07df9abe6de3b531b80a01ac8e84275373b6fbf41b460d3d863921f19d88f"
      "c24c22e91897562a1f73fba468735b90e4a9d06a136d9ecf73b338c6d2e2339a9bd2e7ed411b8391eaa57fd4b42a"
      "88bcf9cd7726815d43fa75a3a6ba0e4a90d0452089ed661e6a82d10442772f0b0b764404e75af7c8163f83c39675"
      "4395baf841686dc3e479899192dccdfec64259521a25ecde5d6c58f80debc287cd9058384a4d1a54ed900d7b46e4"
      "a12c0c62d2d6f8136a6e990cad45a28bf7ca7d9e5932c3a142c5c0f1a7450451ef43fbd36c7a6361372c2e208ab9"
      "6398e39c8f2928dd8544e932bc6c797bc477c07a8239b83cedcb";
  const char* pkcs =
      "7c8d63fd009a8ae6a9b9367ef2fc570b4af8b69b1154729fd6ef013e558f1d92bf21c11fdc0084f055f51890e90f"
      "b788b067091f68057a8e8223c1d44355ac4602613aff465ca8c115b017cd5aeeaee357e2571a1470bd9674297537"
      "0e2f0e214d10251f4952daf64638190d4126ed9695610b279aba97ef8516059a269fa7310db9eb2356ee042d99f5"
      "c114a6bad5c9396ab21be6eaa34e35681ba09b3741cd93ccf77369448e79b03776bab0ab26f1f844449c5009c909"
      "7913aa954c1be8dc99dbfaa27a011c27476d5942bd0a611597ff81000b70613ebbed9f202883e89f8f278a460231"
      "99580dd46296dd4a613a7bde05d6da9b049b2bc086f473f6cfa4";
  const char* pss =
      "83ea11463577318d9bda404616bf89add9b0b349ad86b1c76995299e5151b2b7aab3b812d92c52dd7a09de962bf9"
      "9ba0a4a4f1f49805b4f206f4b4f4d407fc7e3bb361d7948c28487c2aff7af45ea11e4ef81f9b6af966aa5e1a869b"
      "bb4540c44a95bd7bae0e983fd0e05ebc1e6efc372fc9616f42945fd71a12011b54f398a4f51b620e6c9e835913e7"
      "4e8658b0f7fc25870dc125341f460f49ce6b5b2924d824e2df69f4184138a32d1631f2ecf51b8d0da7311d3e2beb"
      "2d79183c00613a2ccb6ff80a3d8efc226ebb8c3c7d63cfb739f0dd3e68c481c68159d7a6e472ea53473bb90b95a1"
      "2d93246507df9403b13811548a7606dd45547ac58b5498c888c5";
  uint8_t exp[] = {0x01, 0x00, 0x01};
  std::vector<uint8_t> N, sig;
  if (!hex_decode(&N, nhex) || !hex_decode(&sig, pkcs)) {
    if (error) *error = "rsa decode";
    return false;
  }
  if (!rsa_pkcs1_sha256_verify(N.data(), N.size(), exp, sizeof(exp), hash, sig.data(),
                              sig.size())) {
    if (error) *error = "rsa pkcs1";
    return false;
  }
  if (!hex_decode(&sig, pss) ||
      !rsa_pss_sha256_verify(N.data(), N.size(), exp, sizeof(exp), hash, sig.data(),
                            sig.size())) {
    if (error) *error = "rsa pss";
    return false;
  }
  sig[0] ^= 1;
  if (rsa_pss_sha256_verify(N.data(), N.size(), exp, sizeof(exp), hash, sig.data(),
                           sig.size())) {
    if (error) *error = "rsa pss accepted a bad signature";
    return false;
  }

  uint8_t ikm[22];
  memset(ikm, 0x0b, sizeof(ikm));
  uint8_t salt[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                    0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c};
  uint8_t info[] = {0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9};
  uint8_t prk[32], okm[42];
  hkdf_extract(salt, sizeof(salt), ikm, sizeof(ikm), prk);
  if (!hex_eq(prk, 32, "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5")) {
    if (error) *error = "hkdf extract";
    return false;
  }
  hkdf_expand(prk, 32, info, sizeof(info), okm, sizeof(okm));
  if (!hex_eq(okm, 42,
              "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b8871858"
              "65")) {
    if (error) *error = "hkdf expand";
    return false;
  }
  return true;
}

}  // namespace crypto

#ifdef HTTP_CRYPTO_MAIN
int main() {
  std::string err;
  if (!crypto::self_test(&err)) {
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  std::printf("ok\n");
  return 0;
}
#endif
