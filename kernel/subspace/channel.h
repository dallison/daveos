#pragma once

/*
 * Kernel-side channel registry for the Subspace server.
 * Allocates SCB/CCB/BCB/buffer SHM under /dev/shm and trigger EventFds.
 *
 * Layout sizes use DaveOS v1 limits (64 channels / 64 slot owners) and a
 * simplified CCB blob large enough for the protocol header + slots. Full
 * vendored shm_layout/atomic_bitset comes when userland publish/subscribe
 * is wired against the same layout.
 */

#include "eventfd.h"
#include "file.h"
#include "kresult.h"
#include "mutex.h"
#include "subspace/messages.h"
#include "subspace/shm_file.h"

#include <cstdint>
#include <string>
#include <vector>

namespace subspace {

inline constexpr int kDaveOsMaxChannels = 64;
inline constexpr int kDaveOsMaxSlotOwners = 64;
inline constexpr int kDaveOsMaxBuffers = 16;
inline constexpr size_t kMaxChannelName = 64;
inline constexpr uint32_t kCcbVersion = 6;
inline constexpr size_t kMessagePrefixSize = 64;

/* Matches SystemControlBlock with kDaveOsMaxChannels. */
inline constexpr size_t kScbSize =
    sizeof(uint16_t) * 7 * static_cast<size_t>(kDaveOsMaxChannels);

/* Generous CCB arena: header + slots + bitset tails. */
inline size_t ccb_size_bytes(int num_slots) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  /* ~1 KiB header + 256 B/slot + bitset pad. */
  return static_cast<size_t>(1024 + num_slots * 256 + 4096);
}

inline size_t bcb_size_bytes() {
  return static_cast<size_t>(kDaveOsMaxBuffers) *
         (sizeof(int32_t) + sizeof(uint64_t));
}

inline size_t buffer_size_bytes(int64_t slot_size, int num_slots) {
  if (slot_size < 0) {
    slot_size = 0;
  }
  if (num_slots < 1) {
    num_slots = 1;
  }
  size_t slot = kMessagePrefixSize + static_cast<size_t>(slot_size);
  slot = (slot + 63u) & ~size_t{63};
  return slot * static_cast<size_t>(num_slots);
}

struct ChannelUser {
  int id = -1;
  bool is_publisher = false;
  bool reliable = false;
  uint32_t owner_pid = 0; /* Process::id that created this user; 0 = kernel */
  KRefPtr<File> trigger; /* eventfd the peer writes to wake this user */
  KRefPtr<File> poll;    /* eventfd this user waits on */
};

struct Channel {
  std::string name;
  int channel_id = -1;
  int num_slots = 0;
  int64_t slot_size = 0;
  bool reliable = false;
  std::vector<uint8_t> type;

  /* Lightweight counters for GetChannelStats (data-plane updates later). */
  uint64_t total_bytes = 0;
  uint64_t total_messages = 0;
  uint64_t total_drops = 0;
  int64_t max_message_size = 0;

  ShmFile ccb;
  ShmFile bcb;
  ShmFile buffer;

  std::vector<ChannelUser> pubs;
  std::vector<ChannelUser> subs;
};

class ChannelTable {
 public:
  [[nodiscard]] KStatus init_scb();
  [[nodiscard]] KRefPtr<File> scb_file() const { return scb_.file; }

  [[nodiscard]] KResult<Channel*> find_or_create(const std::string& name,
                                                 int num_slots,
                                                 int64_t slot_size,
                                                 bool reliable,
                                                 const std::vector<uint8_t>& type);

  [[nodiscard]] Channel* find(const std::string& name);

  [[nodiscard]] KResult<ChannelUser*> add_publisher(Channel* ch, bool reliable,
                                                    uint32_t owner_pid);
  [[nodiscard]] KResult<ChannelUser*> add_subscriber(Channel* ch, bool reliable,
                                                     uint32_t owner_pid);

  [[nodiscard]] KStatus remove_publisher(const std::string& name, int publisher_id);
  [[nodiscard]] KStatus remove_subscriber(const std::string& name,
                                          int subscriber_id);

  /* Drop every publisher/subscriber owned by |pid|. */
  void drop_process(uint32_t pid);

  [[nodiscard]] int channel_count() const {
    return static_cast<int>(channels_.size());
  }

  /* Snapshot under lock for GetChannelInfo / GetChannelStats. */
  void snapshot_info(const std::string& name_filter,
                     std::vector<ChannelInfo>* out);
  void snapshot_stats(const std::string& name_filter,
                      std::vector<ChannelStats>* out);

 private:
  [[nodiscard]] KStatus allocate_channel_memory(Channel* ch);
  [[nodiscard]] KResult<KRefPtr<File>> make_eventfd();
  void maybe_reap_channel(Channel* ch);

  Mutex lock_;
  ShmFile scb_;
  bool scb_ready_ = false;
  int next_channel_id_ = 0;
  int next_pub_id_ = 0;
  int next_sub_id_ = 0;
  uint64_t session_id_ = 1;
  std::vector<Channel> channels_;
};

}  // namespace subspace
