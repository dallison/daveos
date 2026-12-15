#include "wpa_crypto.h"

#include <string.h>

namespace {

/* ---- SHA-1 ---- */
struct Sha1 {
  uint32_t s[5];
  uint64_t bytes;
  uint8_t buf[64];
  size_t n;
};

uint32_t rotl32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

uint32_t load_be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void store_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

void sha1_block(uint32_t st[5], const uint8_t block[64]) {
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

void sha1_init(Sha1* h) {
  h->s[0] = 0x67452301u;
  h->s[1] = 0xefcdab89u;
  h->s[2] = 0x98badcfeu;
  h->s[3] = 0x10325476u;
  h->s[4] = 0xc3d2e1f0u;
  h->bytes = 0;
  h->n = 0;
}

void sha1_update(Sha1* h, const uint8_t* p, size_t len) {
  h->bytes += len;
  while (len > 0) {
    size_t take = 64 - h->n;
    if (take > len) {
      take = len;
    }
    memcpy(h->buf + h->n, p, take);
    h->n += take;
    p += take;
    len -= take;
    if (h->n == 64) {
      sha1_block(h->s, h->buf);
      h->n = 0;
    }
  }
}

void sha1_final(Sha1* h, uint8_t out[20]) {
  uint64_t bits = h->bytes << 3;
  uint8_t pad = 0x80;
  sha1_update(h, &pad, 1);
  pad = 0;
  while (h->n != 56) {
    sha1_update(h, &pad, 1);
  }
  uint8_t lenb[8];
  store_be32(lenb, static_cast<uint32_t>(bits >> 32));
  store_be32(lenb + 4, static_cast<uint32_t>(bits));
  sha1_update(h, lenb, 8);
  for (int i = 0; i < 5; i++) {
    store_be32(out + i * 4, h->s[i]);
  }
}

/* HMAC-SHA1 over a list of segments, so callers need not concatenate. */
void hmac_sha1_parts(const uint8_t* key, size_t key_len,
                     const uint8_t* const* parts, const size_t* lens,
                     size_t nparts, uint8_t out[20]) {
  uint8_t k[64]{};
  if (key_len > 64) {
    WpaCrypto::sha1(key, key_len, k);
  } else {
    memcpy(k, key, key_len);
  }
  uint8_t pad[64];
  Sha1 h;
  for (int i = 0; i < 64; i++) {
    pad[i] = k[i] ^ 0x36;
  }
  sha1_init(&h);
  sha1_update(&h, pad, 64);
  for (size_t i = 0; i < nparts; i++) {
    sha1_update(&h, parts[i], lens[i]);
  }
  uint8_t inner[20];
  sha1_final(&h, inner);
  for (int i = 0; i < 64; i++) {
    pad[i] = k[i] ^ 0x5c;
  }
  sha1_init(&h);
  sha1_update(&h, pad, 64);
  sha1_update(&h, inner, 20);
  sha1_final(&h, out);
}

/* ---- AES-128 (decrypt only; tables derived from GF(2^8) at first use) ---- */
uint8_t sbox[256];
uint8_t inv_sbox[256];
bool aes_ready;

uint8_t gmul(uint8_t a, uint8_t b) {
  uint8_t p = 0;
  for (int i = 0; i < 8; i++) {
    if ((b & 1) != 0) {
      p ^= a;
    }
    bool hi = (a & 0x80) != 0;
    a = static_cast<uint8_t>(a << 1);
    if (hi) {
      a ^= 0x1b;
    }
    b >>= 1;
  }
  return p;
}

uint8_t rotl8(uint8_t v, int n) {
  return static_cast<uint8_t>((v << n) | (v >> (8 - n)));
}

void aes_init() {
  for (int x = 0; x < 256; x++) {
    uint8_t inv = 0;
    if (x != 0) {
      for (int y = 1; y < 256; y++) {
        if (gmul(static_cast<uint8_t>(x), static_cast<uint8_t>(y)) == 1) {
          inv = static_cast<uint8_t>(y);
          break;
        }
      }
    }
    uint8_t s = static_cast<uint8_t>(inv ^ rotl8(inv, 1) ^ rotl8(inv, 2) ^
                                     rotl8(inv, 3) ^ rotl8(inv, 4) ^ 0x63);
    sbox[x] = s;
    inv_sbox[s] = static_cast<uint8_t>(x);
  }
  aes_ready = true;
}

void aes128_expand(const uint8_t key[16], uint8_t rk[176]) {
  memcpy(rk, key, 16);
  uint8_t rcon = 1;
  for (int i = 16; i < 176; i += 4) {
    uint8_t t[4] = {rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1]};
    if (i % 16 == 0) {
      uint8_t first = t[0];
      t[0] = static_cast<uint8_t>(sbox[t[1]] ^ rcon);
      t[1] = sbox[t[2]];
      t[2] = sbox[t[3]];
      t[3] = sbox[first];
      rcon = gmul(rcon, 2);
    }
    for (int j = 0; j < 4; j++) {
      rk[i + j] = static_cast<uint8_t>(rk[i - 16 + j] ^ t[j]);
    }
  }
}

}  // namespace

namespace WpaCrypto {

void sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
  Sha1 h;
  sha1_init(&h);
  sha1_update(&h, data, len);
  sha1_final(&h, out);
}

void hmac_sha1(const uint8_t* key, size_t key_len, const uint8_t* data,
               size_t len, uint8_t out[20]) {
  const uint8_t* parts[1] = {data};
  size_t lens[1] = {len};
  hmac_sha1_parts(key, key_len, parts, lens, 1, out);
}

void pbkdf2_sha1(const uint8_t* pass, size_t pass_len, const uint8_t* salt,
                 size_t salt_len, uint32_t iters, uint8_t* out,
                 size_t out_len) {
  uint32_t block = 1;
  while (out_len > 0) {
    uint8_t ctr[4];
    store_be32(ctr, block);
    const uint8_t* parts[2] = {salt, ctr};
    size_t lens[2] = {salt_len, 4};
    uint8_t u[20];
    uint8_t t[20];
    hmac_sha1_parts(pass, pass_len, parts, lens, 2, u);
    memcpy(t, u, 20);
    for (uint32_t i = 1; i < iters; i++) {
      hmac_sha1(pass, pass_len, u, 20, u);
      for (int j = 0; j < 20; j++) {
        t[j] ^= u[j];
      }
    }
    size_t take = out_len < 20 ? out_len : 20;
    memcpy(out, t, take);
    out += take;
    out_len -= take;
    block++;
  }
}

void prf_sha1(const uint8_t* key, size_t key_len, const char* label,
              const uint8_t* data, size_t data_len, uint8_t* out,
              size_t out_len) {
  const uint8_t zero = 0;
  uint8_t counter = 0;
  while (out_len > 0) {
    const uint8_t* parts[4] = {reinterpret_cast<const uint8_t*>(label), &zero,
                               data, &counter};
    size_t lens[4] = {strlen(label), 1, data_len, 1};
    uint8_t h[20];
    hmac_sha1_parts(key, key_len, parts, lens, 4, h);
    size_t take = out_len < 20 ? out_len : 20;
    memcpy(out, h, take);
    out += take;
    out_len -= take;
    counter++;
  }
}

void aes128_decrypt(const uint8_t key[16], const uint8_t in[16],
                    uint8_t out[16]) {
  if (!aes_ready) {
    aes_init();
  }
  uint8_t rk[176];
  aes128_expand(key, rk);
  uint8_t s[16];
  for (int i = 0; i < 16; i++) {
    s[i] = static_cast<uint8_t>(in[i] ^ rk[160 + i]);
  }
  for (int round = 9; round >= 0; round--) {
    /* InvShiftRows: row r (bytes r, r+4, r+8, r+12) rotates right by r. */
    uint8_t t[16];
    for (int c = 0; c < 4; c++) {
      for (int r = 0; r < 4; r++) {
        t[r + 4 * ((c + r) % 4)] = s[r + 4 * c];
      }
    }
    for (int i = 0; i < 16; i++) {
      s[i] = static_cast<uint8_t>(inv_sbox[t[i]] ^ rk[round * 16 + i]);
    }
    if (round == 0) {
      break;
    }
    for (int c = 0; c < 4; c++) {
      uint8_t a0 = s[4 * c];
      uint8_t a1 = s[4 * c + 1];
      uint8_t a2 = s[4 * c + 2];
      uint8_t a3 = s[4 * c + 3];
      s[4 * c] = static_cast<uint8_t>(gmul(a0, 14) ^ gmul(a1, 11) ^
                                      gmul(a2, 13) ^ gmul(a3, 9));
      s[4 * c + 1] = static_cast<uint8_t>(gmul(a0, 9) ^ gmul(a1, 14) ^
                                          gmul(a2, 11) ^ gmul(a3, 13));
      s[4 * c + 2] = static_cast<uint8_t>(gmul(a0, 13) ^ gmul(a1, 9) ^
                                          gmul(a2, 14) ^ gmul(a3, 11));
      s[4 * c + 3] = static_cast<uint8_t>(gmul(a0, 11) ^ gmul(a1, 13) ^
                                          gmul(a2, 9) ^ gmul(a3, 14));
    }
  }
  memcpy(out, s, 16);
}

bool aes_unwrap(const uint8_t kek[16], const uint8_t* in, size_t in_len,
                uint8_t* out) {
  if (in_len < 24 || (in_len % 8) != 0) {
    return false;
  }
  size_t n = in_len / 8 - 1;
  uint8_t a[8];
  memcpy(a, in, 8);
  memcpy(out, in + 8, n * 8);
  for (int j = 5; j >= 0; j--) {
    for (size_t i = n; i >= 1; i--) {
      uint64_t t = static_cast<uint64_t>(n) * static_cast<uint64_t>(j) + i;
      uint8_t b[16];
      memcpy(b, a, 8);
      for (int k = 0; k < 8; k++) {
        b[7 - k] ^= static_cast<uint8_t>(t >> (8 * k));
      }
      memcpy(b + 8, out + (i - 1) * 8, 8);
      aes128_decrypt(kek, b, b);
      memcpy(a, b, 8);
      memcpy(out + (i - 1) * 8, b + 8, 8);
    }
  }
  for (int k = 0; k < 8; k++) {
    if (a[k] != 0xa6) {
      return false;
    }
  }
  return true;
}

}  // namespace WpaCrypto
