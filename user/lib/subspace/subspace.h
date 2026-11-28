#pragma once

/*
 * DaveOS Subspace C API (v1 local subset).
 * Control plane: DAVEOS_SYS_SUBSPACE_* syscalls.
 * Data plane: mmap CCB/buffer, claim slots, eventfd wakeups.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SUBSPACE_MAX_ERROR 256
#define SUBSPACE_MAX_FDS 32

typedef struct {
  int64_t session_id;
  int scb_fd;
  char error[SUBSPACE_MAX_ERROR];
} SubspaceClient;

typedef struct {
  int channel_id;
  int publisher_id;
  int num_slots;
  int64_t slot_size;
  bool reliable;
  int ccb_fd;
  int bcb_fd;
  int buffer_fd;
  int poll_fd;
  int trigger_fd;
  /* Peer subscriber trigger fds (refreshed by subspace_get_triggers). */
  int sub_trigger_fds[SUBSPACE_MAX_FDS];
  int num_sub_triggers;
  /* Mapped data plane (filled by subspace_publisher_map). */
  void* ccb;
  void* buffer;
  size_t ccb_size;
  size_t buffer_size;
  char error[SUBSPACE_MAX_ERROR];
} SubspacePublisher;

typedef struct {
  int channel_id;
  int subscriber_id;
  int num_slots;
  int64_t slot_size;
  bool reliable;
  int ccb_fd;
  int bcb_fd;
  int buffer_fd;
  int poll_fd;
  int trigger_fd;
  /* Reliable publisher triggers to wake when a slot is retired. */
  int pub_trigger_fds[SUBSPACE_MAX_FDS];
  int num_pub_triggers;
  void* ccb;
  void* buffer;
  size_t ccb_size;
  size_t buffer_size;
  char error[SUBSPACE_MAX_ERROR];
} SubspaceSubscriber;

/* Returns true on success. On failure, client->error is set. */
bool subspace_client_init(SubspaceClient* client, const char* name);

bool subspace_client_close(SubspaceClient* client);

bool subspace_create_publisher(SubspaceClient* client, const char* channel,
                               int num_slots, int64_t slot_size, bool reliable,
                               SubspacePublisher* out);

bool subspace_create_subscriber(SubspaceClient* client, const char* channel,
                                bool reliable, SubspaceSubscriber* out);

bool subspace_remove_publisher(SubspaceClient* client, const char* channel,
                               int publisher_id, char* error_out);

bool subspace_remove_subscriber(SubspaceClient* client, const char* channel,
                                int subscriber_id, char* error_out);

/* Fills *num_pubs / *num_subs for |channel|; returns false on error. */
bool subspace_channel_info(SubspaceClient* client, const char* channel,
                           int* num_pubs, int* num_subs, char* error_out);

/* Refresh publisher's subscriber trigger fd list for |channel|. */
bool subspace_get_triggers(SubspaceClient* client, const char* channel,
                           SubspacePublisher* pub, char* error_out);

/* Map CCB + buffer for publish/subscribe. */
bool subspace_publisher_map(SubspacePublisher* pub);
bool subspace_subscriber_map(SubspaceSubscriber* sub);

/*
 * Unreliable publish: copies |len| bytes into a free slot, marks it available
 * for active subscribers, and writes 1 to each known subscriber trigger fd.
 * Returns ordinal (>0) or 0 on failure (pub->error set).
 */
uint64_t subspace_publish(SubspacePublisher* pub, const void* data, size_t len);

/*
 * Read next available message for this subscriber. If |wait| is true, blocks
 * on poll_fd until a trigger arrives. Copies at most |cap| bytes into |out|
 * and returns the message length, or 0 if none / error (sub->error set).
 */
size_t subspace_read(SubspaceSubscriber* sub, void* out, size_t cap, bool wait);

#ifdef __cplusplus
}
#endif
