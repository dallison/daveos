// SPDX-License-Identifier: Apache-2.0
// C davewm client: 640x512 XRGB8888 window that prints HID press/release.

#include "proto/davewm_phaser_c/proto/davewm.phaser.c.h"
#include "subspace.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
  kProtoVersion = 1,
  kBusSlots = 64,
  kBusSlotSize = 4096,
  kWidth = 640,
  kHeight = 512,
  kStride = kWidth * 4,
};

typedef struct {
  SubspaceClient client;
  SubspacePublisher requests;
  SubspaceSubscriber events;
  uint32_t client_id;
  uint32_t window_id;
} Wm;

static bool publish_request(Wm* wm, phaser_davewm_ClientMessage* msg) {
  PhaserBytes native = phaser_davewm_ClientMessage_native_payload(msg);
  SubspacePublisherSlot slot;
  bool ok = false;
  if (native.data == NULL || native.size == 0) {
    phaser_free(native.data);
    return false;
  }
  if (!subspace_get_message_buffer(&wm->requests, native.size, &slot) ||
      slot.buffer == NULL || slot.capacity < native.size) {
    subspace_cancel_publish(&wm->requests);
    phaser_free(native.data);
    return false;
  }
  memcpy(slot.buffer, native.data, native.size);
  ok = subspace_publish_message(&wm->requests, native.size) != 0;
  phaser_free(native.data);
  return ok;
}

static void drain_poll_fd(int fd) {
  struct pollfd pfd;
  uint64_t junk = 0;
  if (fd < 0) {
    return;
  }
  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, 0) > 0) {
    (void)read(fd, &junk, sizeof(junk));
  }
}

static bool read_event(Wm* wm, phaser_davewm_ServerMessage** out, bool wait) {
  SubspaceMessage incoming;
  phaser_davewm_ServerMessage* msg;
  /* Clear the trigger before reading so a later poll can block. */
  drain_poll_fd(wm->events.poll_fd);
  if (!subspace_read_message(&wm->events, &incoming, wait) ||
      incoming.buffer == NULL || incoming.length == 0) {
    return false;
  }
  msg = phaser_davewm_ServerMessage_new(incoming.length + 64);
  if (msg == NULL ||
      !phaser_davewm_ServerMessage_parse_native_payload(
          msg, (const uint8_t*)incoming.buffer, incoming.length)) {
    phaser_davewm_ServerMessage_free(msg);
    (void)subspace_release_message(&wm->events, &incoming);
    return false;
  }
  (void)subspace_release_message(&wm->events, &incoming);
  *out = msg;
  return true;
}

static bool wait_hello(Wm* wm, uint32_t* screen_w, uint32_t* screen_h) {
  int i;
  for (i = 0; i < 40; i++) {
    phaser_davewm_ServerMessage* msg = NULL;
    while (read_event(wm, &msg, false)) {
      if (phaser_davewm_ServerMessage_has_hello_reply(msg)) {
        phaser_davewm_HelloReply* reply =
            phaser_davewm_ServerMessage_hello_reply(msg);
        uint32_t id = phaser_davewm_HelloReply_client_id(reply);
        PhaserBytes err = phaser_davewm_HelloReply_error(reply);
        bool match = id == wm->client_id && (err.data == NULL || err.size == 0);
        if (match) {
          *screen_w = phaser_davewm_HelloReply_screen_width(reply);
          *screen_h = phaser_davewm_HelloReply_screen_height(reply);
        }
        phaser_free(err.data);
        phaser_davewm_HelloReply_free(reply);
        phaser_davewm_ServerMessage_free(msg);
        if (match) {
          return true;
        }
        continue;
      }
      phaser_davewm_ServerMessage_free(msg);
    }
    {
      struct pollfd pfd;
      pfd.fd = wm->events.poll_fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if (poll(&pfd, 1, 50) < 0 && errno != EINTR) {
        return false;
      }
    }
  }
  return false;
}

static uint32_t wait_window(Wm* wm) {
  int i;
  for (i = 0; i < 40; i++) {
    phaser_davewm_ServerMessage* msg = NULL;
    while (read_event(wm, &msg, false)) {
      if (phaser_davewm_ServerMessage_has_window_id(msg)) {
        phaser_davewm_WindowId* wid = phaser_davewm_ServerMessage_window_id(msg);
        uint32_t id = 0;
        if (phaser_davewm_WindowId_client_id(wid) == wm->client_id) {
          PhaserBytes err = phaser_davewm_WindowId_error(wid);
          if (err.data == NULL || err.size == 0) {
            id = phaser_davewm_WindowId_id(wid);
          }
          phaser_free(err.data);
        }
        phaser_davewm_WindowId_free(wid);
        phaser_davewm_ServerMessage_free(msg);
        if (id != 0) {
          return id;
        }
        continue;
      }
      phaser_davewm_ServerMessage_free(msg);
    }
    {
      struct pollfd pfd;
      pfd.fd = wm->events.poll_fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if (poll(&pfd, 1, 50) < 0 && errno != EINTR) {
        return 0;
      }
    }
  }
  return 0;
}

static bool make_shm(const char* name, size_t bytes, int* fd_out,
                     uint8_t** map_out) {
  int fd;
  void* p;
  (void)shm_unlink(name);
  fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (fd < 0) {
    return false;
  }
  if (ftruncate(fd, (off_t)bytes) != 0) {
    close(fd);
    shm_unlink(name);
    return false;
  }
  p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    close(fd);
    shm_unlink(name);
    return false;
  }
  memset(p, 0, bytes);
  *fd_out = fd;
  *map_out = (uint8_t*)p;
  return true;
}

int main(void) {
  Wm wm;
  uint32_t screen_w = 0;
  uint32_t screen_h = 0;
  char shm_name[64];
  int shm_fd = -1;
  uint8_t* pixels = NULL;
  uint32_t x;
  uint32_t y;
  bool running = true;

  memset(&wm, 0, sizeof(wm));
  if (!subspace_client_init(&wm.client, "davewm-c-win")) {
    fprintf(stderr, "davewm-c-win: subspace init failed: %s\n", wm.client.error);
    return 1;
  }
  wm.client_id = (uint32_t)getpid();
  if (!subspace_create_subscriber(&wm.client, "/davewm/events", true,
                                  &wm.events)) {
    fprintf(stderr, "davewm-c-win: events: %s\n", wm.events.error);
    return 1;
  }
  {
    SubspacePublisherOptions opts;
    memset(&opts, 0, sizeof(opts));
    opts.num_slots = kBusSlots;
    opts.slot_size = kBusSlotSize;
    opts.reliable = true;
    opts.max_slot_size = 256 * 1024;
    if (!subspace_create_publisher_opts(&wm.client, "/davewm/requests", &opts,
                                        &wm.requests)) {
      fprintf(stderr, "davewm-c-win: requests: %s\n", wm.requests.error);
      return 1;
    }
  }

  {
    phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
    phaser_davewm_Hello* hello = phaser_davewm_ClientMessage_mutable_hello(msg);
    const char* name = "davewm-c-win";
    phaser_davewm_Hello_set_version(hello, kProtoVersion);
    phaser_davewm_Hello_set_client_id(hello, wm.client_id);
    phaser_davewm_Hello_set_client_name(hello, (const uint8_t*)name,
                                        strlen(name));
    phaser_davewm_Hello_free(hello);
    if (!publish_request(&wm, msg) || !wait_hello(&wm, &screen_w, &screen_h)) {
      fprintf(stderr, "davewm-c-win: hello failed\n");
      phaser_davewm_ClientMessage_free(msg);
      return 1;
    }
    phaser_davewm_ClientMessage_free(msg);
  }

  {
    phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
    phaser_davewm_CreateWindow* cw =
        phaser_davewm_ClientMessage_mutable_create_window(msg);
    const char* title = "C window";
    phaser_davewm_CreateWindow_set_title(cw, (const uint8_t*)title,
                                         strlen(title));
    phaser_davewm_CreateWindow_set_width(cw, kWidth);
    phaser_davewm_CreateWindow_set_height(cw, kHeight);
    phaser_davewm_CreateWindow_set_x(cw, -1);
    phaser_davewm_CreateWindow_set_y(cw, -1);
    phaser_davewm_CreateWindow_set_client_id(cw, wm.client_id);
    phaser_davewm_CreateWindow_free(cw);
    if (!publish_request(&wm, msg)) {
      fprintf(stderr, "davewm-c-win: create_window publish failed\n");
      phaser_davewm_ClientMessage_free(msg);
      return 1;
    }
    phaser_davewm_ClientMessage_free(msg);
    wm.window_id = wait_window(&wm);
    if (wm.window_id == 0) {
      fprintf(stderr, "davewm-c-win: no window id\n");
      return 1;
    }
  }

  snprintf(shm_name, sizeof(shm_name), "/davewm-c-%u", wm.window_id);
  if (!make_shm(shm_name, (size_t)kStride * kHeight, &shm_fd, &pixels)) {
    fprintf(stderr, "davewm-c-win: shm failed\n");
    return 1;
  }
  for (y = 0; y < kHeight; y++) {
    for (x = 0; x < kWidth; x++) {
      uint32_t color = 0x00102848u;
      if (((x / 32) + (y / 32)) & 1u) {
        color = 0x00c04020u;
      }
      memcpy(pixels + (size_t)y * kStride + (size_t)x * 4, &color, 4);
    }
  }

  {
    phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
    phaser_davewm_SetBuffer* sb =
        phaser_davewm_ClientMessage_mutable_set_buffer(msg);
    phaser_davewm_SetBuffer_set_id(sb, wm.window_id);
    phaser_davewm_SetBuffer_set_shm_path(sb, (const uint8_t*)shm_name,
                                         strlen(shm_name));
    phaser_davewm_SetBuffer_set_width(sb, kWidth);
    phaser_davewm_SetBuffer_set_height(sb, kHeight);
    phaser_davewm_SetBuffer_set_stride(sb, kStride);
    phaser_davewm_SetBuffer_set_format(sb, 1);
    phaser_davewm_SetBuffer_free(sb);
    if (!publish_request(&wm, msg)) {
      fprintf(stderr, "davewm-c-win: set_buffer failed\n");
      phaser_davewm_ClientMessage_free(msg);
      return 1;
    }
    phaser_davewm_ClientMessage_free(msg);
  }
  {
    phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
    phaser_davewm_Damage* d = phaser_davewm_ClientMessage_mutable_damage(msg);
    phaser_davewm_Damage_set_id(d, wm.window_id);
    phaser_davewm_Damage_set_x(d, 0);
    phaser_davewm_Damage_set_y(d, 0);
    phaser_davewm_Damage_set_width(d, (int32_t)kWidth);
    phaser_davewm_Damage_set_height(d, (int32_t)kHeight);
    phaser_davewm_Damage_free(d);
    if (!publish_request(&wm, msg)) {
      fprintf(stderr, "davewm-c-win: damage failed\n");
      phaser_davewm_ClientMessage_free(msg);
      return 1;
    }
    phaser_davewm_ClientMessage_free(msg);
  }

  printf("davewm-c-win: window %u %ux%u screen %ux%u\n", wm.window_id, kWidth,
         kHeight, screen_w, screen_h);
  fflush(stdout);

  while (running) {
    phaser_davewm_ServerMessage* msg = NULL;
    struct pollfd pfd;
    pfd.fd = wm.events.poll_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 250) < 0 && errno != EINTR) {
      break;
    }
    while (read_event(&wm, &msg, false)) {
      if (phaser_davewm_ServerMessage_has_key(msg)) {
        phaser_davewm_Key* key = phaser_davewm_ServerMessage_key(msg);
        if (phaser_davewm_Key_window_id(key) == wm.window_id &&
            phaser_davewm_Key_hid(key) != 0) {
          printf("davewm-c-win: hid %u %s\n", phaser_davewm_Key_hid(key),
                 phaser_davewm_Key_pressed(key) ? "down" : "up");
          fflush(stdout);
        }
        phaser_davewm_Key_free(key);
      } else if (phaser_davewm_ServerMessage_has_close(msg)) {
        phaser_davewm_Close* close_msg = phaser_davewm_ServerMessage_close(msg);
        if (phaser_davewm_Close_window_id(close_msg) == wm.window_id) {
          running = false;
        }
        phaser_davewm_Close_free(close_msg);
      }
      phaser_davewm_ServerMessage_free(msg);
    }
  }

  if (pixels != NULL) {
    munmap(pixels, (size_t)kStride * kHeight);
  }
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  shm_unlink(shm_name);
  subspace_subscriber_close(&wm.events);
  subspace_publisher_close(&wm.requests);
  subspace_client_close(&wm.client);
  return 0;
}
