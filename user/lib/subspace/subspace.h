#pragma once

/*
 * DaveOS Subspace C API (v1 local subset).
 * Control plane: DAVEOS_SYS_SUBSPACE_* syscalls.
 * Data plane: mmap CCB/buffers, claim slots, eventfd wakeups.
 * Channels may grow via multi-buffer resize (slot_size expands).
 * Optional CRC32 checksums (AArch64 CRC instructions by default) and
 * retirement notifications (pipe of retired slot ids).
 * Zero-copy: get_message_buffer / publish_message and
 * read_message / release_message.
 * Explicit publisher buffer leases: acquire / reclaim / publish / release.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#if defined(__cplusplus)
#include <cstdint>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SUBSPACE_MAX_ERROR 256
/* One RPC, Linux SCM_MAX_FD. Must match kernel/subspace/server.h kMaxRpcFds. */
#ifndef SUBSPACE_MAX_FDS
#define SUBSPACE_MAX_FDS 253
#endif
/* Payload segments in one channel. Must match SUBSPACE_MAX_BUFFERS in the
 * kernel control block (341 keeps the buffer control block one page). */
#ifndef SUBSPACE_MAX_BUFFERS
#define SUBSPACE_MAX_BUFFERS 341
#endif
#ifndef SUBSPACE_MAX_OUTSTANDING_LEASES
#define SUBSPACE_MAX_OUTSTANDING_LEASES 16
#endif
#ifndef SUBSPACE_MAX_SLOTS
#define SUBSPACE_MAX_SLOTS 64
#endif

typedef struct SubspaceSplitBufferInfo {
  const char* channel_name;
  uint64_t session_id;
  uint32_t buffer_index;
  uint32_t slot_id;
  bool is_prefix;
  uint64_t full_size;
  uint64_t allocation_size;
  uintptr_t handle;
} SubspaceSplitBufferInfo;

typedef struct SubspaceSplitBufferMapping {
  uintptr_t handle;
  void* address;
  size_t size;
  void* private_data;
  int fd;
} SubspaceSplitBufferMapping;

typedef struct SubspaceSplitBufferCallbacks {
  bool (*allocate)(const SubspaceSplitBufferInfo* info,
                   SubspaceSplitBufferMapping* mapping, void* user_data);
  bool (*map)(const SubspaceSplitBufferInfo* info,
              SubspaceSplitBufferMapping* mapping, void* user_data);
  bool (*unmap)(const SubspaceSplitBufferInfo* info,
                const SubspaceSplitBufferMapping* mapping, void* user_data);
  bool (*free)(const SubspaceSplitBufferInfo* info,
               const SubspaceSplitBufferMapping* mapping, void* user_data);
  void* user_data;
} SubspaceSplitBufferCallbacks;

typedef struct {
  int64_t session_id;
  int scb_fd;
  void* scb; /* mapped SystemControlBlock; shared by all channel users */
  size_t scb_size;
  char error[SUBSPACE_MAX_ERROR];
} SubspaceClient;

typedef struct {
  int num_slots;
  int64_t slot_size;
  bool reliable; /* false: unreliable, matching upstream defaults */
  bool fixed_size;
  int32_t checksum_size; /* 0=off, 4=CRC32 */
  int32_t metadata_size; /* user metadata bytes stored in each prefix */
  bool notify_retirement;
  int64_t max_slot_size; /* 0 = uncapped */
  /* Max unpublished slots via acquire/reclaim (default 1). */
  int32_t max_outstanding_slot_leases;
  bool use_split_buffers;
  bool activate; /* unreliable publishers: send an activation message */
  SubspaceSplitBufferCallbacks split_callbacks;
} SubspacePublisherOptions;

typedef struct {
  bool reliable; /* false: unreliable, matching upstream defaults */
  bool use_split_buffers; /* subscribers learn from server; callbacks optional */
  bool checksum; /* verify publisher checksums */
  bool pass_checksum_errors;
  bool pass_activation; /* deliver activation messages instead of hiding them */
  SubspaceSplitBufferCallbacks split_callbacks;
} SubspaceSubscriberOptions;

typedef struct {
  int channel_id;
  int publisher_id;
  int num_slots;
  int64_t slot_size;
  int64_t max_slot_size;
  bool reliable;
  bool fixed_size;
  int32_t checksum_size;
  int32_t metadata_size;
  int32_t prefix_size;
  bool activate;
  void* scb; /* borrowed from SubspaceClient */
  int ccb_fd;
  int bcb_fd;
  int buffer_fd;
  int poll_fd;
  int trigger_fd;
  int retirement_fd; /* read end when notify_retirement; else -1 */
  int sub_trigger_fds[SUBSPACE_MAX_FDS];
  int num_sub_triggers;
  int retirement_fds[SUBSPACE_MAX_FDS]; /* write ends for peer retirement */
  int num_retirement_fds;
  void* ccb;
  size_t ccb_size;
  int buffer_fds[SUBSPACE_MAX_BUFFERS];
  void* buffers[SUBSPACE_MAX_BUFFERS];
  size_t buffer_sizes[SUBSPACE_MAX_BUFFERS];
  int64_t buffer_slot_sizes[SUBSPACE_MAX_BUFFERS];
  int num_buffers;
  /* Split: payload arena FDs/maps (kernel default) or per-slot callback ptrs. */
  bool use_split_buffers;
  int payload_fds[SUBSPACE_MAX_BUFFERS];
  void* payloads[SUBSPACE_MAX_BUFFERS];
  size_t payload_sizes[SUBSPACE_MAX_BUFFERS];
  /* Heap tables indexed [buf * SUBSPACE_MAX_SLOTS + slot]; null until mapped. */
  void** split_slot_payloads;
  uintptr_t* split_slot_handles;
  void** split_slot_private;
  SubspaceSplitBufferCallbacks split_callbacks;
  void* buffer;
  size_t buffer_size;
  /* Implicit GetMessageBuffer lease (-1 / nullptr when none). */
  int pending_slot_id;
  int pending_buffer_index;
  void* pending_buffer;
  size_t pending_capacity;
  /* Explicit AcquireBufferLease table. */
  int32_t max_outstanding_slot_leases;
  int num_leases;
  uint64_t next_lease_id;
  uint64_t lease_ids[SUBSPACE_MAX_OUTSTANDING_LEASES];
  int lease_slot_ids[SUBSPACE_MAX_OUTSTANDING_LEASES];
  int lease_buffer_indexes[SUBSPACE_MAX_OUTSTANDING_LEASES];
  void* lease_buffers[SUBSPACE_MAX_OUTSTANDING_LEASES];
  size_t lease_capacities[SUBSPACE_MAX_OUTSTANDING_LEASES];
  char channel_name[64];
  char error[SUBSPACE_MAX_ERROR];
} SubspacePublisher;

typedef struct {
  int channel_id;
  int subscriber_id;
  int num_slots;
  int64_t slot_size;
  bool reliable;
  int32_t checksum_size;
  int32_t metadata_size;
  int32_t prefix_size;
  bool verify_checksum;
  bool pass_checksum_errors;
  bool pass_activation;
  int ccb_fd;
  int bcb_fd;
  int buffer_fd;
  int poll_fd;
  int trigger_fd;
  int pub_trigger_fds[SUBSPACE_MAX_FDS];
  int num_pub_triggers;
  int retirement_fds[SUBSPACE_MAX_FDS];
  int num_retirement_fds;
  void* ccb;
  size_t ccb_size;
  int buffer_fds[SUBSPACE_MAX_BUFFERS];
  void* buffers[SUBSPACE_MAX_BUFFERS];
  size_t buffer_sizes[SUBSPACE_MAX_BUFFERS];
  int64_t buffer_slot_sizes[SUBSPACE_MAX_BUFFERS];
  int num_buffers;
  bool use_split_buffers;
  int payload_fds[SUBSPACE_MAX_BUFFERS];
  void* payloads[SUBSPACE_MAX_BUFFERS];
  size_t payload_sizes[SUBSPACE_MAX_BUFFERS];
  /* Heap tables indexed [buf * SUBSPACE_MAX_SLOTS + slot]; null until mapped. */
  void** split_slot_payloads;
  uintptr_t* split_slot_handles;
  void** split_slot_private;
  SubspaceSplitBufferCallbacks split_callbacks;
  void* buffer;
  size_t buffer_size;
  /* Held zero-copy read (-1 when none). */
  int held_slot_id;
  int held_buffer_index;
  char channel_name[64];
  char error[SUBSPACE_MAX_ERROR];
} SubspaceSubscriber;

typedef struct {
  void* buffer;
  size_t capacity;
  int slot_id;
  int buffer_index;
} SubspacePublisherSlot;

/* Explicit unpublished-slot lease. buffer==NULL means temporarily unavailable. */
typedef struct {
  void* buffer;
  size_t buffer_size;
  int32_t slot_id;
  uint64_t lease_id;
  int buffer_index;
} SubspacePublisherBufferLease;

typedef struct {
  const void* buffer;
  size_t length;
  uint64_t ordinal;
  uint64_t timestamp;
  int slot_id;
  int buffer_index;
  bool checksum_error;
  bool is_activation;
} SubspaceMessage;

bool subspace_client_init(SubspaceClient* client, const char* name);
bool subspace_client_close(SubspaceClient* client);

bool subspace_create_publisher(SubspaceClient* client, const char* channel,
                               int num_slots, int64_t slot_size, bool reliable,
                               SubspacePublisher* out);

bool subspace_create_publisher_opts(SubspaceClient* client, const char* channel,
                                    const SubspacePublisherOptions* opts,
                                    SubspacePublisher* out);

bool subspace_create_subscriber(SubspaceClient* client, const char* channel,
                                bool reliable, SubspaceSubscriber* out);

bool subspace_create_subscriber_opts(SubspaceClient* client, const char* channel,
                                     const SubspaceSubscriberOptions* opts,
                                     SubspaceSubscriber* out);

/*
 * Use one end of a private channel whose fds came from somewhere other than
 * the Subspace server. The channel is reliable, has one publisher and one
 * subscriber, and never resizes. Takes ownership of the fds, also on failure.
 * Waking the other end is up to the caller. Free with subspace_*_close.
 */
typedef struct {
  int ccb_fd;
  int buffer_fd;
  int poll_fd; /* eventfd this end waits on */
  int num_slots;
  int64_t slot_size;
  int user_id;
} SubspacePrivateChannel;
bool subspace_attach_publisher(const SubspacePrivateChannel* channel,
                               SubspacePublisher* out);
bool subspace_attach_subscriber(const SubspacePrivateChannel* channel,
                                SubspaceSubscriber* out);
/* Attach a private-channel publisher allowed |max_leases| outstanding
 * explicit buffer leases at once (Phase D2 NIC RX rings; the plain attach
 * allows 1). Capped at SUBSPACE_MAX_OUTSTANDING_LEASES. */
bool subspace_attach_publisher_leases(const SubspacePrivateChannel* channel,
                                      int32_t max_leases,
                                      SubspacePublisher* out);

bool subspace_remove_publisher(SubspaceClient* client, const char* channel,
                               int publisher_id, char* error_out);

bool subspace_remove_subscriber(SubspaceClient* client, const char* channel,
                                int subscriber_id, char* error_out);

bool subspace_channel_info(SubspaceClient* client, const char* channel,
                           int* num_pubs, int* num_subs, char* error_out);

bool subspace_get_triggers(SubspaceClient* client, const char* channel,
                           SubspacePublisher* pub, char* error_out);

bool subspace_resize_channel(SubspaceClient* client, const char* channel,
                             int64_t new_slot_size, SubspacePublisher* pub,
                             char* error_out);

bool subspace_publisher_refresh_buffers(SubspaceClient* client,
                                        SubspacePublisher* pub);
bool subspace_subscriber_refresh_buffers(SubspaceClient* client,
                                         SubspaceSubscriber* sub);

bool subspace_publisher_map(SubspacePublisher* pub);
bool subspace_subscriber_map(SubspaceSubscriber* sub);

/* Unmap SHM and close FDs. Safe after remove_* (or instead, for local cleanup). */
void subspace_publisher_close(SubspacePublisher* pub);
void subspace_subscriber_close(SubspaceSubscriber* sub);

uint64_t subspace_publish(SubspacePublisher* pub, const void* data, size_t len);

/*
 * Zero-copy publish: claim a writable SHM slot (|max_size| bytes needed;
 * 0 means full slot_size), fill *buffer, then publish_message(|len|).
 * A second get without publish returns the same lease if capacity suffices.
 */
bool subspace_get_message_buffer(SubspacePublisher* pub, size_t max_size,
                                 SubspacePublisherSlot* out);
uint64_t subspace_publish_message(SubspacePublisher* pub, size_t len);
void subspace_cancel_publish(SubspacePublisher* pub);

/*
 * Explicit publisher buffer leases (do not mix with get_message_buffer on
 * the same publisher). Unavailable returns buffer==NULL without an error.
 * Stale lease_id is rejected. reclaim takes a retired slot_id.
 */
SubspacePublisherBufferLease subspace_acquire_publisher_buffer(
    SubspacePublisher* pub);
SubspacePublisherBufferLease subspace_reclaim_publisher_buffer(
    SubspacePublisher* pub, int32_t slot_id);
uint64_t subspace_publish_publisher_buffer(SubspacePublisher* pub,
                                           SubspacePublisherBufferLease lease,
                                           size_t len);
bool subspace_release_publisher_buffer(SubspacePublisher* pub,
                                       SubspacePublisherBufferLease lease);

size_t subspace_read(SubspaceSubscriber* sub, void* out, size_t cap, bool wait);

/*
 * Zero-copy read: |buffer| points into SHM. Call release_message when done.
 * A new read_message auto-releases any previously held message.
 */
bool subspace_read_message(SubspaceSubscriber* sub, SubspaceMessage* out,
                           bool wait);
/* Like subspace_read_message, but does not auto-release any previously read
 * message so the caller may hold multiple slots at once (e.g. a NIC TX ring)
 * and release each with subspace_release_message(). */
bool subspace_read_message_keep(SubspaceSubscriber* sub, SubspaceMessage* out,
                                bool wait);
/* Newest unread message in the subscriber's available slots. Skips older
 * unread messages. Does not wait. */
bool subspace_read_newest_message(SubspaceSubscriber* sub, SubspaceMessage* out);

/* Writable metadata for the publisher's current slot, or empty when none. */
void* subspace_publisher_metadata(SubspacePublisher* pub, size_t* size_out);
/* Read-only metadata for the subscriber's held message, or empty when none. */
const void* subspace_subscriber_metadata(SubspaceSubscriber* sub,
                                         size_t* size_out);
bool subspace_release_message(SubspaceSubscriber* sub,
                              const SubspaceMessage* msg);

/*
 * CRC32 override. |fn| signature matches IEEE CRC32 update (seed with
 * 0xFFFFFFFF, invert the final result). Pass nullptr to restore the default
 * (AArch64 CRC instructions, or a table fallback).
 */
typedef uint32_t (*SubspaceCrc32Fn)(uint32_t crc, const uint8_t* data,
                                    size_t length);
void subspace_set_crc32(SubspaceCrc32Fn fn);

#ifdef __cplusplus
}
#endif
