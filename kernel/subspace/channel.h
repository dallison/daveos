#pragma once

/*
 * Kernel-side channel registry for the Subspace server.
 * Allocates SCB/CCB/BCB/buffer SHM under /dev/shm and trigger EventFds.
 *
 * CCB uses upstream Subspace shm_layout v6 (lock-free protocol). The CCB SHM
 * object is allocated with contiguous pages so ChannelView works in-kernel.
 */

#include "eventfd.h"
#include "file.h"
#include "kresult.h"
#include "mutex.h"
#include "subspace/pubsub.h"
#include "subspace/shm_file.h"
#include "subspace/shm_layout.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace subspace {

/* Write |slot_id| to every publisher retirement write-end on |ch|. */
void notify_slot_retired(Channel* ch, int slot_id);

/* Snapshot rows for GetChannelInfo / discovery (not a wire type). */
struct ChannelInfo {
  std::string name;
  int channel_id = -1;
  int64_t slot_size = 0;
  int32_t num_slots = 0;
  std::vector<uint8_t> type;
  int32_t num_pubs = 0;
  int32_t num_subs = 0;
  bool is_reliable = false;
  bool is_local = true;
};

struct ChannelStats {
  std::string name;
  uint64_t total_bytes = 0;
  uint64_t total_messages = 0;
  uint64_t total_drops = 0;
  int64_t max_message_size = 0;
  int64_t slot_size = 0;
  int32_t num_slots = 0;
  int32_t num_pubs = 0;
  int32_t num_subs = 0;
};

struct ChannelUser {
  int id = -1;
  bool is_publisher = false;
  bool reliable = false;
  bool notify_retirement = false;
  uint32_t owner_pid = 0; /* Process::id that created this user; 0 = kernel */
  /* Publisher: unpublished slots via AcquireBufferLease (default 1). */
  int32_t max_outstanding_slot_leases = 1;
  /* Subscriber: concurrent held messages (default 1). */
  int32_t max_active_messages = 1;
  /* One eventfd: peers write trigger; owner waits on the same File via poll. */
  KRefPtr<File> trigger;
  KRefPtr<File> poll;
  /* Retirement pipe (publisher with notify_retirement): read for owner,
   * write distributed to peers so they can push retired slot ids. */
  KRefPtr<File> retirement_read;
  KRefPtr<File> retirement_write;
};

struct Channel {
  std::string name;
  int channel_id = -1;
  /* Socket channels have anonymous backing and no userspace control plane.
   * Their reliable-slot accounting must not use the user-mapped SCB. */
  bool socket_owned = false;
  ChannelCounters socket_counters{};
  int num_slots = 0;
  int64_t slot_size = 0;
  int64_t max_slot_size = 0; /* 0 = uncapped */
  bool reliable = false;
  bool fixed_size = false;
  bool use_split_buffers = false;
  int32_t checksum_size = 0; /* 0=off, 4=CRC32 */
  int32_t metadata_size = 0;
  std::vector<uint8_t> type;

  ShmFile ccb;
  ShmFile bcb;
  /*
   * buffers[i]: contiguous [prefix|payload] arenas, or prefix-only when
   * use_split_buffers. payload_buffers[i] holds the matching payload arena
   * (empty when contiguous). buffer_slot_sizes[i] is payload capacity.
   */
  std::vector<ShmFile> buffers;
  std::vector<ShmFile> payload_buffers;
  std::vector<int64_t> buffer_slot_sizes;

  std::vector<ChannelUser> pubs;
  std::vector<ChannelUser> subs;
};

class ChannelTable {
 public:
  [[nodiscard]] KStatus init_scb();
  [[nodiscard]] KRefPtr<File> scb_file() const { return scb_.file; }
  /* Upstream SCB counters: ClaimSlotReliable reads num_reliable_subs. */
  [[nodiscard]] ChannelCounters* counters_for(Channel* ch);
  void record_update(Channel* ch, bool is_pub, bool add, bool reliable);

  [[nodiscard]] KResult<Channel*> find_or_create(
      const std::string& name, int num_slots, int64_t slot_size, bool reliable,
      const std::vector<uint8_t>& type, bool use_split_buffers = false,
      int32_t checksum_size = 0, int32_t metadata_size = 0);

  /* Public RPCs must never return a socket's control, buffer or trigger fds. */
  [[nodiscard]] Channel* find(const std::string& name, bool socket = false);

  [[nodiscard]] KResult<ChannelUser*> add_publisher(
      Channel* ch, bool reliable, uint32_t owner_pid,
      bool notify_retirement = false, int32_t max_outstanding_slot_leases = 1);
  [[nodiscard]] KResult<ChannelUser*> add_subscriber(
      Channel* ch, bool reliable, uint32_t owner_pid,
      int32_t max_active_messages = 1);

  [[nodiscard]] KStatus remove_publisher(const std::string& name,
                                         int publisher_id, bool socket = false,
                                         uint32_t caller_pid = 0);
  [[nodiscard]] KStatus remove_subscriber(const std::string& name,
                                          int subscriber_id,
                                          bool socket = false,
                                          uint32_t caller_pid = 0);
  [[nodiscard]] bool has_publisher_for_pid(const Channel* ch,
                                           uint32_t pid) const;

  void drop_process(uint32_t pid);

  [[nodiscard]] int channel_count() const {
    return static_cast<int>(channels_.size());
  }

  void snapshot_info(const std::string& name_filter,
                     std::vector<ChannelInfo>* out);
  void snapshot_stats(const std::string& name_filter,
                      std::vector<ChannelStats>* out);

  /* Kernel-native publisher/subscriber (owner_pid = 0). */
  [[nodiscard]] KResult<Publisher> create_publisher(const std::string& name,
                                                    int num_slots,
                                                    int64_t slot_size,
                                                    bool reliable,
                                                    bool socket = false);
  [[nodiscard]] KResult<Subscriber> create_subscriber(const std::string& name,
                                                      bool reliable,
                                                      bool socket = false);

  /*
   * Grow |ch| to at least |new_slot_size| by attaching a new message buffer.
   * No-op (success) if already large enough. Fails if fixed_size or over cap.
   */
  [[nodiscard]] KStatus resize_channel(Channel* ch, int64_t new_slot_size);

  /*
   * Rebuild |name| with a new slot count and slot size. Callers drop the
   * publisher first and create it again afterwards. Subscribers stay and
   * are attached to the new control block. Unread messages are discarded.
   */
  [[nodiscard]] KStatus replace_geometry(const std::string& name, int num_slots,
                                        int64_t slot_size, bool socket = false);

 private:
  [[nodiscard]] Channel* find_any(const std::string& name);
  [[nodiscard]] std::shared_ptr<Channel> find_shared(const Channel* ch);
  [[nodiscard]] KStatus allocate_channel_memory(Channel* ch);
  [[nodiscard]] KStatus attach_buffer(Channel* ch, int64_t slot_size);
  [[nodiscard]] KResult<KRefPtr<File>> make_eventfd();
  void maybe_reap_channel(Channel* ch);

  Mutex lock_;
  ShmFile scb_;
  bool scb_ready_ = false;
  int next_channel_id_ = 0;
  uint64_t session_id_ = 1;
  std::vector<std::shared_ptr<Channel>> channels_;
};

}  // namespace subspace
