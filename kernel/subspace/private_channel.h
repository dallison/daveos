#pragma once

/*
 * One end of a Subspace channel whose other end is an untrusted process.
 *
 * The peer maps the control block and slots read-write and uses the ordinary
 * Subspace client. The kernel's Publisher and Subscriber are not safe here:
 * they take slot ids, virtual channel ids and bitset sizes from the control
 * block, and retry for as long as it keeps changing. This end follows the
 * same slot protocol for one reliable publisher and one reliable subscriber,
 * but no value read from shared memory is used as an index, a size that is
 * not checked, or a loop bound. A peer that breaks the protocol can only lose
 * or corrupt its own messages.
 *
 * The channel has anonymous backing and is not in the ChannelTable, so it
 * can not be discovered or opened by name. Callers serialize all access.
 */

#include "eventfd.h"
#include "file.h"
#include "kresult.h"
#include "subspace/shm_file.h"
#include "subspace/shm_layout.h"

#include <cstddef>
#include <cstdint>

namespace subspace {

class PrivateChannel {
 public:
  static constexpr int kSlots = 64;
  static constexpr int64_t kSlotSize = 1024;
  /* The only publisher and the only subscriber. */
  static constexpr int kUserId = 0;

  [[nodiscard]] KStatus create(const char* name);

  /* Kernel as publisher. Copies |data| into a slot and wakes the peer.
   * Again when the peer has not released any slot. Never waits. */
  [[nodiscard]] KStatus publish(const void* data, size_t len);

  enum class Taken : uint8_t { Empty, Message, Corrupt };
  /* Kernel as subscriber. Copies the oldest message into |out|, which holds
   * kSlotSize bytes, and gives the slot back. */
  [[nodiscard]] Taken take(void* out, size_t* len);

  /* Wake whoever waits on trigger(): the peer, for a message or a slot. */
  void wake();

  [[nodiscard]] const KRefPtr<File>& control_file() const { return ccb_.file; }
  [[nodiscard]] const KRefPtr<File>& buffer_file() const { return buf_.file; }
  [[nodiscard]] const KRefPtr<File>& trigger() const { return trigger_; }

 private:
  [[nodiscard]] ChannelView view() const {
    return ChannelView(ccb_base_, kSlots, /*queue_arena_size=*/0);
  }
  [[nodiscard]] uint8_t* prefix(int slot) const {
    return buf_base_ + SlotStride(kSlotSize) * static_cast<size_t>(slot);
  }
  [[nodiscard]] uint8_t* payload(int slot) const {
    return prefix(slot) + kMessagePrefixSize;
  }

  ShmFile ccb_;
  ShmFile buf_;
  /* The backing stays allocated for as long as the ShmFiles above. */
  ChannelControlBlock* ccb_base_ = nullptr;
  uint8_t* buf_base_ = nullptr;
  KRefPtr<File> trigger_;
  uint64_t next_ordinal_ = 1;
  int next_slot_ = 0;
};

}  // namespace subspace
