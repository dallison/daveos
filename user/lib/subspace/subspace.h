#pragma once

/*
 * DaveOS Subspace C API (v1 local subset).
 * Control plane uses DAVEOS_SYS_SUBSPACE_* syscalls; data plane maps the
 * returned shm FDs. Publish/subscribe against full shm_layout comes later —
 * v1 exposes buffers + trigger/poll eventfds for demos.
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
  int ccb_fd;
  int bcb_fd;
  int buffer_fd;
  int poll_fd;
  int trigger_fd;
  char error[SUBSPACE_MAX_ERROR];
} SubspacePublisher;

typedef struct {
  int channel_id;
  int subscriber_id;
  int num_slots;
  int64_t slot_size;
  int ccb_fd;
  int bcb_fd;
  int buffer_fd;
  int poll_fd;
  int trigger_fd;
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

#ifdef __cplusplus
}
#endif
