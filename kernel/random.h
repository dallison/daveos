#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Kernel random bytes for getrandom(2) and AT_RANDOM.
 *
 * ChaCha20 with fast key erasure: every fill() ends by replacing the key
 * with fresh keystream, so earlier output cannot be recomputed from a later
 * key. The key is set by init() from /chosen/rng-seed (host entropy when
 * the launcher passes --rng-seed-from-host) mixed with the generic counter.
 * Without a host seed, output is only as unpredictable as boot-time counter
 * jitter; seeded_from_host() reports that case.
 */
namespace Random {

void init();

/* Fill |buf| with |len| random bytes. Initialises lazily if needed. */
void fill(void* buf, size_t len);

/* True if init() keyed the generator from a host-provided DTB seed. */
bool seeded_from_host();

}  // namespace Random
