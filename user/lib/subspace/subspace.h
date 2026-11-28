#pragma once

/*
 * DaveOS Subspace C API (v1 local subset).
 * Control plane: DAVEOS_SYS_SUBSPACE_* syscalls.
 * Data plane: mmap CCB/buffers, claim slots, eventfd wakeups.
 * Channels may grow via multi-buffer resize (slot_size expands).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SUBSPACE_MAX_ERROR 256
#define SUBSPACE_MAX_FDS 32
#define SUBSPACE_MAX_BUFFERS 16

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
  int64_t max_slot_size; /* 0 = uncapped */
  bool reliable;
  bool fixed_size;
  int ccb_fd;
  int bcb_fd;
  int buffer_fd; /* newest buffer; also buffers[num_buffers-1] */
  int poll_fd;
  int trigger_fd;
  int sub_trigger_fds[SUBSPACE_MAX_FDS];
  int num_sub_triggers;
  /* Mapped data plane. */
  void* ccb;
  size_t ccb_size;
  int buffer_fds[SUBSPACE_MAX_BUFFERS];
  void* buffers[SUBSPACE_MAX_BUFFERS];
  size_t buffer_sizes[SUBSPACE_MAX_BUFFERS];
  int64_t buffer_slot_sizes[SUBSPACE_MAX_BUFFERS];
  int num_buffers;
  /* Compat aliases for the newest mapped buffer. */
  void* buffer;
  size_t buffer_size;
  char channel_name[64];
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
  int pub_trigger_fds[SUBSPACE_MAX_FDS];
  int num_pub_triggers;
  void* ccb;
  size_t ccb_size;
  int buffer_fds[SUBSPACE_MAX_BUFFERS];
  void* buffers[SUBSPACE_MAX_BUFFERS];
  size_t buffer_sizes[SUBSPACE_MAX_BUFFERS];
  int64_t buffer_slot_sizes[SUBSPACE_MAX_BUFFERS];
  int num_buffers;
  void* buffer;
  size_t buffer_size;
  char channel_name[64];
  char error[SUBSPACE_MAX_ERROR];
} SubspaceSubscriber;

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

bool subspace_channel_info(SubspaceClient* client, const char* channel,
                           int* num_pubs, int* num_subs, char* error_out);

bool subspace_get_triggers(SubspaceClient* client, const char* channel,
                           SubspacePublisher* pub, char* error_out);

/*
 * Grow |channel| so slot_size is at least |new_slot_size|. Updates pub maps
 * when |pub| is non-null. Returns false on fixed-size / error.
 */
bool subspace_resize_channel(SubspaceClient* client, const char* channel,
                             int64_t new_slot_size, SubspacePublisher* pub,
                             char* error_out);

/* Refresh mapped buffers from the server (after peer resize). */
bool subspace_publisher_refresh_buffers(SubspaceClient* client,
                                        SubspacePublisher* pub);
bool subspace_subscriber_refresh_buffers(SubspaceClient* client,
                                         SubspaceSubscriber* sub);

bool subspace_publisher_map(SubspacePublisher* pub);
bool subspace_subscriber_map(SubspaceSubscriber* sub);

/*
 * Publish |len| bytes. If |len| exceeds slot_size and the channel is not
 * fixed-size, auto-resizes (requires channel_name set on |pub|).
 */
uint64_t subspace_publish(SubspacePublisher* pub, const void* data, size_t len);

size_t subspace_read(SubspaceSubscriber* sub, void* out, size_t cap, bool wait);

#ifdef __cplusplus
}
#endif
