#pragma once

/*
 * How a userland driver process connects to the kernel.
 *
 * A supervisor calls DAVEOS_SYS_SERVICE_BIND for a service class. The
 * returned binding fd reserves that class's device node until it is closed.
 * DAVEOS_SERVICE_IOC_ENDPOINT on the binding returns an endpoint fd for one
 * generation of the service, which the supervisor hands to the driver.
 *
 * The supervisor also picks the transport. Both carry the messages of
 * proto/service.proto, one Phaser buffer each, with any read or write data at
 * DAVEOS_SERVICE_PAYLOAD_OFFSET. DAVEOS_SERVICE_IOC_ATTACH describes it.
 *
 *   SUBSPACE  Two private Subspace channels shared with the driver, which
 *             subscribes to requests and publishes replies, both in place.
 *   PIPE      read(2) on the endpoint returns one request, or 0 once it is
 *             revoked. write(2) sends one reply. Shares no memory.
 *
 * The endpoint fd is the driver's lifetime: its final close fails every
 * outstanding call, whoever still maps a channel. poll(2) on it reports
 * POLLHUP once the kernel side has been revoked.
 */

#include <stdint.h>

/* x0 = DAVEOS_SERVICE_CLASS_*, x1 = DAVEOS_SERVICE_TRANSPORT_*. CAP_SYS_MODULE. Returns a
 * close-on-exec binding fd. EBUSY when another driver owns the device. */
#define DAVEOS_SYS_SERVICE_BIND (0x1000 + 74)

#define DAVEOS_SERVICE_CLASS_GPIO 1u
/* A device that only moves data, to test and measure the transports. */
#define DAVEOS_SERVICE_CLASS_BENCH 2u
/* Userspace AF_INET / AF_INET6 socket service (Phase D). */
#define DAVEOS_SERVICE_CLASS_NET 3u
#define DAVEOS_SVCBENCH_PATH "/dev/svcbench"
#define DAVEOS_SVCBENCH_RDEV (240u << 20)
#define DAVEOS_SVCBENCH_MAX 65536u

#define DAVEOS_SERVICE_TRANSPORT_DEFAULT 0u /* the class's own choice */
#define DAVEOS_SERVICE_TRANSPORT_SUBSPACE 1u
#define DAVEOS_SERVICE_TRANSPORT_PIPE 2u

/* Largest Phaser message, and where a payload starts if there is one. */
#define DAVEOS_SERVICE_PAYLOAD_OFFSET 1024u

/* ServiceRequest::version and ServiceReply::version. */
#define DAVEOS_SERVICE_VERSION 2u

/* Binding ioctl. Returns a close-on-exec endpoint fd. EBUSY while the
 * previous generation is still alive. */
#define DAVEOS_SERVICE_IOC_ENDPOINT 0x5301u
/* Endpoint ioctl. Fills a DaveosServiceAttach. Its fds are close-on-exec, and
 * -1 on a pipe. EBUSY after the first call. */
#define DAVEOS_SERVICE_IOC_ATTACH 0x5302u
/* Endpoint ioctl. Fills a DaveosServiceStats. */
#define DAVEOS_SERVICE_IOC_STATS 0x5303u
/* Endpoint ioctls for board-authorized hardware grants (Phase C). */
#define DAVEOS_SERVICE_IOC_MMIO_MAP 0x5304u
#define DAVEOS_SERVICE_IOC_MMIO_RW 0x5305u
#define DAVEOS_SERVICE_IOC_IRQ_ATTACH 0x5306u
#define DAVEOS_SERVICE_IOC_IRQ_ACK 0x5307u
#define DAVEOS_SERVICE_IOC_DMA_ALLOC 0x5308u
#define DAVEOS_SERVICE_IOC_DMA_FREE 0x5309u
#define DAVEOS_SERVICE_IOC_PINMUX_INFO 0x530au
#define DAVEOS_SERVICE_IOC_PINMUX_CLAIM 0x530bu

#define DAVEOS_SERVICE_DMA_TO_DEVICE 1u
#define DAVEOS_SERVICE_DMA_FROM_DEVICE 2u
#define DAVEOS_SERVICE_DMA_BIDIR 3u

struct DaveosServiceMmioMap {
  uint32_t grant_id; /* in: board-authorized MMIO grant index */
  uint32_t flags;    /* in: reserved (0) */
  uint64_t va;       /* out: mapped user virtual address */
  uint64_t size;     /* out: mapped byte size */
};

struct DaveosServiceMmioRw {
  uint32_t grant_id; /* in: board-authorized MMIO grant index */
  uint32_t offset;   /* in: byte offset within grant */
  uint32_t width;    /* in: 1, 2, 4, or 8 bytes */
  uint32_t is_write; /* in: 0 = read, 1 = write */
  uint64_t value;    /* in (write) / out (read) */
};

struct DaveosServiceIrqAttach {
  uint32_t grant_id; /* in: board-authorized IRQ grant index */
  int32_t event_fd;  /* out: close-on-exec eventfd signaled on IRQ */
};

struct DaveosServiceDmaAlloc {
  uint32_t size;      /* in: bytes (page-aligned, <= 65536) */
  uint32_t direction; /* in: DAVEOS_SERVICE_DMA_* */
  uint32_t handle;    /* out: opaque kernel DMA buffer handle */
  uint32_t reserved;
  uint64_t va;        /* out: mapped user virtual address (never raw PA) */
};

struct DaveosServiceDmaFree {
  uint32_t handle;   /* in: handle from DMA_ALLOC */
  uint32_t quiesced; /* in: 1 if device DMA is confirmed stopped, else 0 */
};

struct DaveosServicePinmuxInfo {
  uint64_t reserved_mask; /* out: GPIO pins owned by kernel/other peripherals */
};

struct DaveosServicePinmuxClaim {
  uint64_t mask; /* in: GPIO pins to claim; released when the endpoint dies */
};

struct DaveosServiceChannel {
  int32_t ccb_fd;     /* control block, mapped shared */
  int32_t buffer_fd;  /* message slots, mapped shared */
  int32_t trigger_fd; /* eventfd the driver waits on */
  int32_t num_slots;
  int32_t slot_size;
  int32_t user_id; /* the driver's publisher or subscriber id */
};

struct DaveosServiceAttach {
  uint32_t transport;
  uint32_t message_max; /* payload offset plus the largest payload */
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
