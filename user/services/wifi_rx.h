#pragma once

#include "wifi_service.h"

#include <errno.h>
#include <string.h>

namespace wifi {

enum class Rx { Scratch, Consumed, Dropped, Fatal };

// Only a refusal before CMD53 permits another read of the same FIFO tail.
constexpr bool needs_scratch(Rx result) { return result == Rx::Scratch; }

/* first is the already-read SDPCM block. The caller checked the hardware
 * length and its complement. Never retry a possibly consumed FIFO tail. */
template <class Peer, class Transfer>
Rx receive(Peer& peer, const uint8_t* first, uint16_t length, Transfer transfer) {
  constexpr uint32_t block = 64;
  const uint32_t rounded = (length + block - 1) & ~(block - 1);
  if (rounded < block + 256 || (first[5] & 0xf) != 2) return Rx::Scratch;
  const uint32_t bdc = first[7];
  if (bdc < 12 || bdc + 4 > block || (first[bdc] >> 4) != 2)
    return Rx::Scratch;
  const uint32_t eth = bdc + 4 + first[bdc + 3] * 4u;
  if ((eth & 3) || eth + 14 > block ||
      (first[eth + 12] == 0x88 && first[eth + 13] == 0x8e))
    return Rx::Scratch;

  auto lease = peer.acquire();
  if (!lease.buffer) return Rx::Scratch;
  if (rounded - eth > lease.buffer_size) {
    peer.release(lease);
    return Rx::Scratch;
  }
  DaveosSdio io{};
  io.op = DAVEOS_SDIO_RX_LEASE;
  io.net_generation = peer.net_generation();
  io.slot = lease.slot_id;
  io.offset = block - eth;
  io.len = rounded - block;
  const long rc = transfer(io);
  if (rc == -EAGAIN || rc == -EFAULT) {
    peer.release(lease);
    // A confirmed controller abort has already advanced the FIFO.
    return rc == -EAGAIN ? Rx::Scratch : Rx::Dropped;
  }
  if (rc != 0) return Rx::Fatal;  // Do not recycle a possibly active DMA target.
  // The Ethernet prefix shares a cache line with DMA. Write it only after
  // invalidation, then publish exactly the Ethernet bytes, never SDIO padding.
  memcpy(lease.buffer, first + eth, io.offset);
  (void)peer.publish(lease, length - eth);
  return Rx::Consumed;
}

}  // namespace wifi
