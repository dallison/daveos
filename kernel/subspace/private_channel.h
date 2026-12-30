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
  /* The only publisher and the only subscriber. */
  static constexpr int kUserId = 0;

  [[nodiscard]] KStatus create(const char* name, int64_t slot_size);

  /* Kernel as publisher. Copies |head|, then |tail_len| bytes at |user_tail|
   * in the current process, into a slot and wakes the peer. Again when the
   * peer has not released any slot. Never waits for one. */
  [[nodiscard]] KStatus publish(const void* head, size_t head_len,
                                uintptr_t user_tail, size_t tail_len,
                                bool tail_is_kernel = false);

  struct Message {
    /* In the slot: the peer can change it at any time. */
    const uint8_t* data = nullptr;
    size_t size = 0; /* at most slot_size() */
    int slot = -1;
    uint64_t refs = 0;
    uint64_t ordinal = 0;
  };
  enum class Taken : uint8_t { Empty, Message, Corrupt };
  /* Kernel as subscriber. The oldest message, which stays in its slot until
   * release(). Corrupt slots have been released. */
  [[nodiscard]] Taken take(Message* out);
  void release(const Message& msg);

  /* Wake whoever waits on trigger(): the peer, for a message or a slot. */
  void wake();

  /* Physical address of slot payload + |off|, for programming a device
   * descriptor (Phase D2 NIC drivers). publisher_pa requires the peer's
   * publisher to hold the slot as an unpublished lease;
   * subscriber_pa requires a kernel-published message still pending for
   * the peer. A slot failing its check yields Inval, which catches a
   * driver that posts a slot it no longer owns. */
  [[nodiscard]] KResult<uintptr_t> publisher_pa(int slot, size_t off) const;
  [[nodiscard]] KResult<uintptr_t> subscriber_pa(int slot, size_t off) const;

  [[nodiscard]] int64_t slot_size() const { return slot_size_; }
  [[nodiscard]] const KRefPtr<File>& control_file() const { return ccb_.file; }
  [[nodiscard]] const KRefPtr<File>& buffer_file() const { return buf_.file; }
  [[nodiscard]] const KRefPtr<File>& trigger() const { return trigger_; }

 private:
  [[nodiscard]] ChannelView view() const {
    return ChannelView(ccb_base_, kSlots, /*queue_arena_size=*/0);
  }
  [[nodiscard]] uint8_t* prefix(int slot) const {
    return buf_base_ + SlotStride(slot_size_) * static_cast<size_t>(slot);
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
  int64_t slot_size_ = 0;
};

}  // namespace subspace
