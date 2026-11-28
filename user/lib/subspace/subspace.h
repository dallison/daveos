#pragma once

/*
 * DaveOS Subspace C API (v1 local subset).
 * Control plane: DAVEOS_SYS_SUBSPACE_* syscalls.
 * Data plane: mmap CCB/buffers, claim slots, eventfd wakeups.
 * Channels may grow via multi-buffer resize (slot_size expands).
 * Optional CRC32 checksums (AArch64 CRC instructions by default) and
 * retirement notifications (pipe of retired slot ids).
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
  int num_slots;
  int64_t slot_size;
  bool reliable;
  bool fixed_size;
  int32_t checksum_size; /* 0=off, 4=CRC32 */
  bool notify_retirement;
  int64_t max_slot_size; /* 0 = uncapped */
} SubspacePublisherOptions;

typedef struct {
  int channel_id;
  int publisher_id;
  int num_slots;
  int64_t slot_size;
  int64_t max_slot_size;
  bool reliable;
  bool fixed_size;
  int32_t checksum_size;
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
  int32_t checksum_size;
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

bool subspace_create_publisher_opts(SubspaceClient* client, const char* channel,
                                    const SubspacePublisherOptions* opts,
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

bool subspace_resize_channel(SubspaceClient* client, const char* channel,
                             int64_t new_slot_size, SubspacePublisher* pub,
                             char* error_out);

bool subspace_publisher_refresh_buffers(SubspaceClient* client,
                                        SubspacePublisher* pub);
bool subspace_subscriber_refresh_buffers(SubspaceClient* client,
                                         SubspaceSubscriber* sub);

bool subspace_publisher_map(SubspacePublisher* pub);
bool subspace_subscriber_map(SubspaceSubscriber* sub);

uint64_t subspace_publish(SubspacePublisher* pub, const void* data, size_t len);

size_t subspace_read(SubspaceSubscriber* sub, void* out, size_t cap, bool wait);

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
