#pragma once

/*
 * In-kernel Subspace publisher / subscriber.
 * Operates on the same CCB/buffer SHM and EventFd triggers as userland.
 * CCB must fit in one SHM page (enforced at channel allocate).
 */

#include "kresult.h"
#include "subspace/shm_layout.h"

#include <cstddef>
#include <cstdint>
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
      channel_ = o.channel_;
      table_ = o.table_;
      publisher_id_ = o.publisher_id_;
      reliable_ = o.reliable_;
      ccb_ = o.ccb_;
      o.channel_ = nullptr;
      o.table_ = nullptr;
      o.publisher_id_ = -1;
      o.ccb_ = nullptr;
    }
    return *this;
  }
  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;

  [[nodiscard]] bool valid() const {
    return channel_ != nullptr && ccb_ != nullptr && publisher_id_ >= 0;
  }
  [[nodiscard]] int id() const { return publisher_id_; }
  [[nodiscard]] Channel* channel() const { return channel_; }
  [[nodiscard]] bool reliable() const { return reliable_; }

  /*
   * Copy |len| bytes into a free slot and wake subscribers.
   * Reliable publishers yield until a slot is free.
   */
  [[nodiscard]] KResult<uint64_t> publish(const void* data, size_t len);

 private:
  friend class ChannelTable;
  Channel* channel_ = nullptr;
  ChannelTable* table_ = nullptr;
  int publisher_id_ = -1;
  bool reliable_ = false;
  ChannelControlBlock* ccb_ = nullptr;
};

class Subscriber {
 public:
  Subscriber() = default;
  Subscriber(Subscriber&& o) noexcept { *this = std::move(o); }
  Subscriber& operator=(Subscriber&& o) noexcept {
    if (this != &o) {
      channel_ = o.channel_;
      table_ = o.table_;
      subscriber_id_ = o.subscriber_id_;
      reliable_ = o.reliable_;
      ccb_ = o.ccb_;
      o.channel_ = nullptr;
      o.table_ = nullptr;
      o.subscriber_id_ = -1;
      o.ccb_ = nullptr;
    }
    return *this;
  }
  Subscriber(const Subscriber&) = delete;
  Subscriber& operator=(const Subscriber&) = delete;

  [[nodiscard]] bool valid() const {
    return channel_ != nullptr && ccb_ != nullptr && subscriber_id_ >= 0;
  }
  [[nodiscard]] int id() const { return subscriber_id_; }
  [[nodiscard]] Channel* channel() const { return channel_; }

  /*
   * Copy the next available message into |out| (up to |cap|).
   * If |wait|, yields until a message arrives. Returns message length.
   */
  [[nodiscard]] KResult<size_t> read(void* out, size_t cap, bool wait);

 private:
  friend class ChannelTable;
  Channel* channel_ = nullptr;
  ChannelTable* table_ = nullptr;
  int subscriber_id_ = -1;
  bool reliable_ = false;
  ChannelControlBlock* ccb_ = nullptr;
};

}  // namespace subspace
