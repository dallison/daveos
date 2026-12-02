#include "random.h"

#include "cmdline.h"
#include "irqsave.h"

#include <string.h>

namespace {

uint32_t g_key[8];
uint64_t g_counter = 0;
bool g_ready = false;
bool g_host_seeded = false;

uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

void quarter_round(uint32_t* x, int a, int b, int c, int d) {
  x[a] += x[b];
  x[d] ^= x[a];
  x[d] = rotl(x[d], 16);
  x[c] += x[d];
  x[b] ^= x[c];
  x[b] = rotl(x[b], 12);
  x[a] += x[b];
  x[d] ^= x[a];
  x[d] = rotl(x[d], 8);
  x[c] += x[d];
  x[b] ^= x[c];
  x[b] = rotl(x[b], 7);
}

/* One ChaCha20 block: 256-bit key, 64-bit block counter, zero nonce. */
void chacha20_block(const uint32_t key[8], uint64_t counter, uint8_t out[64]) {
  uint32_t in[16] = {0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u,
                     key[0],      key[1],      key[2],      key[3],
                     key[4],      key[5],      key[6],      key[7],
                     static_cast<uint32_t>(counter),
                     static_cast<uint32_t>(counter >> 32), 0u, 0u};
  uint32_t x[16];
  memcpy(x, in, sizeof(x));
  for (int i = 0; i < 10; i++) {
    quarter_round(x, 0, 4, 8, 12);
    quarter_round(x, 1, 5, 9, 13);
    quarter_round(x, 2, 6, 10, 14);
    quarter_round(x, 3, 7, 11, 15);
    quarter_round(x, 0, 5, 10, 15);
    quarter_round(x, 1, 6, 11, 12);
    quarter_round(x, 2, 7, 8, 13);
    quarter_round(x, 3, 4, 9, 14);
  }
  for (int i = 0; i < 16; i++) {
    uint32_t v = x[i] + in[i];
    out[i * 4 + 0] = static_cast<uint8_t>(v);
    out[i * 4 + 1] = static_cast<uint8_t>(v >> 8);
    out[i * 4 + 2] = static_cast<uint8_t>(v >> 16);
    out[i * 4 + 3] = static_cast<uint8_t>(v >> 24);
  }
}

/* Replace the key with the first 32 bytes of fresh keystream. */
void rekey() {
  uint8_t b[64];
  chacha20_block(g_key, g_counter++, b);
  for (int i = 0; i < 8; i++) {
    g_key[i] = static_cast<uint32_t>(b[i * 4]) |
               (static_cast<uint32_t>(b[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(b[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(b[i * 4 + 3]) << 24);
  }
}

uint64_t counter_now() {
  uint64_t v;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
  return v;
}

}  // namespace

namespace Random {

void init() {
  IrqSave irq;
  memset(g_key, 0, sizeof(g_key));
  g_counter = 0;

  /* Fold the host seed (up to 64 bytes) into a 32-byte key. */
  uint8_t kb[32] = {0};
  size_t n = 0;
  const uint8_t* seed = Cmdline::rng_seed(&n);
  for (size_t i = 0; i < n; i++) {
    kb[i % sizeof(kb)] ^= seed[i];
  }
  g_host_seeded = n >= 32;

  /* Boot-time counter jitter. Always mixed in; it is the only entropy when
   * no host seed was passed. */
  for (int i = 0; i < 32; i++) {
    uint64_t t = counter_now();
    kb[i % sizeof(kb)] ^= static_cast<uint8_t>(t ^ (t >> 8) ^ (t >> 17));
  }
  for (int i = 0; i < 8; i++) {
    g_key[i] = static_cast<uint32_t>(kb[i * 4]) |
               (static_cast<uint32_t>(kb[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(kb[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(kb[i * 4 + 3]) << 24);
  }
  rekey();
  rekey();
  g_ready = true;
}

void fill(void* buf, size_t len) {
  if (!g_ready) {
    init();
  }
  IrqSave irq;
  auto* out = static_cast<uint8_t*>(buf);
  uint8_t block[64];
  size_t pos = sizeof(block);
  for (size_t i = 0; i < len; i++) {
    if (pos == sizeof(block)) {
      chacha20_block(g_key, g_counter++, block);
      pos = 0;
    }
    out[i] = block[pos++];
  }
  rekey();
}

bool seeded_from_host() { return g_host_seeded; }

}  // namespace Random
