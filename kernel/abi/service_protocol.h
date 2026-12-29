#pragma once

/*
 * How a userland driver process connects to the kernel.
 *
 * A supervisor calls DAVEOS_SYS_SERVICE_BIND for a service class. The
 * returned binding fd reserves that class's device node until it is closed.
 * DAVEOS_SERVICE_IOC_ENDPOINT on the binding returns an endpoint fd for one
 * generation of the service, which the supervisor hands to the driver.
 *
 * The driver calls DAVEOS_SERVICE_IOC_ATTACH on the endpoint once to receive
 * two private Subspace channels: it subscribes to one for requests and
 * publishes replies on the other. Slots hold native Phaser messages from
 * proto/service.proto. The driver reads requests and builds replies in place.
 *
 * The endpoint fd is the driver's lifetime: its final close fails every
 * outstanding call, whoever still maps the channels. poll(2) on it reports
 * POLLHUP once the kernel side has been revoked.
 */

#include <stdint.h>

/* x0 = DAVEOS_SERVICE_CLASS_*, x1 = flags (0). CAP_SYS_MODULE. Returns a
 * close-on-exec binding fd. EBUSY when another driver owns the device. */
#define DAVEOS_SYS_SERVICE_BIND (0x1000 + 74)

#define DAVEOS_SERVICE_CLASS_GPIO 1u

/* ServiceRequest::version and ServiceReply::version. */
#define DAVEOS_SERVICE_VERSION 2u

/* Binding ioctl. Returns a close-on-exec endpoint fd. EBUSY while the
 * previous generation is still alive. */
#define DAVEOS_SERVICE_IOC_ENDPOINT 0x5301u
/* Endpoint ioctl. Fills a DaveosServiceAttach with close-on-exec fds. EBUSY
 * after the first call. */
#define DAVEOS_SERVICE_IOC_ATTACH 0x5302u
/* Endpoint ioctl. Fills a DaveosServiceStats. */
#define DAVEOS_SERVICE_IOC_STATS 0x5303u

struct DaveosServiceChannel {
  int32_t ccb_fd;     /* control block, mapped shared */
  int32_t buffer_fd;  /* message slots, mapped shared */
  int32_t trigger_fd; /* eventfd the driver waits on */
  int32_t num_slots;
  int32_t slot_size;
  int32_t user_id; /* the driver's publisher or subscriber id */
};

struct DaveosServiceAttach {
  struct DaveosServiceChannel requests; /* driver subscribes */
  struct DaveosServiceChannel replies;  /* driver publishes */
  /* The replies channel's subscriber trigger. Writing 8 bytes makes the
   * kernel complete every published reply before the write returns. EIO once
   * the endpoint is revoked. The kernel is not told when the driver frees a
   * request slot, and notices it could not queue wait for the next doorbell,
   * so a driver that has freed num_slots requests since it last rang must
   * ring before it sleeps. */
  int32_t doorbell_fd;
  int32_t reserved;
};

struct DaveosServiceStats {
  uint64_t completed; /* replies that finished a call */
  uint64_t stale;     /* no such request: cancelled, answered or forged */
  uint64_t malformed; /* not a valid reply to the request it names */
  uint64_t corrupt;   /* slots that broke the channel protocol */
};
