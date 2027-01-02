#pragma once

/*
 * In-kernel Subspace publisher / subscriber.
 * Operates on the same CCB/buffer SHM and EventFd triggers as userland.
 * CCB may span multiple SHM pages; accesses use per-page kernel pointers.
 */

#include "file.h"
#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace subspace {

struct Channel;
class ChannelTable;

class Publisher {
 public:
  Publisher() = default;
  Publisher(Publisher&& o) noexcept { *this = std::move(o); }
  Publisher& operator=(Publisher&& o) noexcept {
    if (this != &o) {
      cancel_publish();
      channel_ = std::move(o.channel_);
      table_ = o.table_;
      publisher_id_ = o.publisher_id_;
      reliable_ = o.reliable_;
      pending_slot_id_ = o.pending_slot_id_;
      pending_buffer_index_ = o.pending_buffer_index_;
      pending_payload_ = o.pending_payload_;
      pending_capacity_ = o.pending_capacity_;
      o.table_ = nullptr;
      o.publisher_id_ = -1;
      o.pending_slot_id_ = -1;
      o.pending_buffer_index_ = -1;
      o.pending_payload_ = nullptr;
      o.pending_capacity_ = 0;
    }
    return *this;
  }
  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;

  [[nodiscard]] bool valid() const {
    return channel_ != nullptr && publisher_id_ >= 0;
  }
  [[nodiscard]] int id() const { return publisher_id_; }
  [[nodiscard]] Channel* channel() const { return channel_.get(); }
  [[nodiscard]] bool reliable() const { return reliable_; }

  /*
   * Copy |len| bytes into a free slot and wake subscribers.
   * Reliable publishers yield until a slot is free.
   */
  [[nodiscard]] KResult<uint64_t> publish(const void* data, size_t len);

  /* Zero-copy: claim SHM payload, fill it, then publish_message(|len|). */
  struct SlotLease {
    void* payload = nullptr;
    size_t capacity = 0;
    int slot_id = -1;
    int buffer_index = -1;
  };
  /*
   * Claim a slot. |wait| false returns Again immediately when none is free
   * (reliable publishers included). The default waits, as before.
   */
  [[nodiscard]] KResult<SlotLease> get_message_buffer(size_t max_size = 0,
                                                      bool wait = true);
  [[nodiscard]] KResult<uint64_t> publish_message(size_t len);
  void cancel_publish();
  /* Reliable publishers send a 1-byte activation message at create. */
  [[nodiscard]] KStatus activate();

  [[nodiscard]] bool has_pending() const { return pending_slot_id_ >= 0; }
  /* True when get_message_buffer(wait=false) can claim a slot now. */
  [[nodiscard]] bool slot_ready() const;
  /* The same, but not counting a slot this publisher already holds. */
  [[nodiscard]] bool unclaimed_slot_ready() const;
  [[nodiscard]] int pending_slot() const { return pending_slot_id_; }
  [[nodiscard]] int pending_buffer_index() const {
    return pending_buffer_index_;
  }
  [[nodiscard]] size_t pending_capacity() const { return pending_capacity_; }
  /* Eventfd the owner polls for a free reliable slot. */
  [[nodiscard]] KRefPtr<File> poll_file() const;

 private:
  friend class ChannelTable;
  std::shared_ptr<Channel> channel_;
  ChannelTable* table_ = nullptr;
  int publisher_id_ = -1;
  bool reliable_ = false;
  int pending_slot_id_ = -1;
  int pending_buffer_index_ = -1;
  void* pending_payload_ = nullptr;
  size_t pending_capacity_ = 0;
};

class Subscriber {
 public:
  Subscriber() = default;
  Subscriber(Subscriber&& o) noexcept { *this = std::move(o); }
  Subscriber& operator=(Subscriber&& o) noexcept {
    if (this != &o) {
      if (held_slot_id_ >= 0 && channel_ != nullptr) {
        Message held;
        held.slot_id = held_slot_id_;
        (void)release_message(held);
      }
      channel_ = std::move(o.channel_);
      table_ = o.table_;
      subscriber_id_ = o.subscriber_id_;
      reliable_ = o.reliable_;
      held_slot_id_ = o.held_slot_id_;
      o.table_ = nullptr;
      o.subscriber_id_ = -1;
      o.held_slot_id_ = -1;
    }
    return *this;
  }
  Subscriber(const Subscriber&) = delete;
  Subscriber& operator=(const Subscriber&) = delete;

  [[nodiscard]] bool valid() const {
    return channel_ != nullptr && subscriber_id_ >= 0;
  }
  [[nodiscard]] int id() const { return subscriber_id_; }
  [[nodiscard]] Channel* channel() const { return channel_.get(); }

  /*
   * Copy the next available message into |out| (up to |cap|).
   * If |wait|, yields until a message arrives. Returns message length.
   */
  [[nodiscard]] KResult<size_t> read(void* out, size_t cap, bool wait);

  /* Zero-copy: |buffer| is SHM; call release_message when finished. */
  struct Message {
    const void* buffer = nullptr;
    size_t length = 0;
    uint64_t ordinal = 0;
    int slot_id = -1;
    int buffer_index = -1;
  };
  [[nodiscard]] KResult<Message> read_message(bool wait);
  [[nodiscard]] KStatus release_message(const Message& msg);
  /* Drop messages already in the ring so this subscriber only sees later
   * publishes. Pipe fan-out readers use this: each extra fd starts empty. */
  [[nodiscard]] KStatus skip_existing();

 private:
  friend class ChannelTable;
  std::shared_ptr<Channel> channel_;
  ChannelTable* table_ = nullptr;
  int subscriber_id_ = -1;
  bool reliable_ = false;
  int held_slot_id_ = -1;
};

}  // namespace subspace
