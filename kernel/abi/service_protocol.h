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
/* Userspace TCP sockets and IP segment exchange (Subspace only). */
#define DAVEOS_SERVICE_CLASS_NET 3u
/* Userspace NIC driver (Phase D2): the driver owns a board NIC behind a
 * pair of raw-frame Subspace channels instead of the Phaser request/reply
 * pair. See DaveosServiceNicAnnounce below. Subspace transport only. */
#define DAVEOS_SERVICE_CLASS_NETNIC 4u
/* Userspace filesystem service (Phase E). */
#define DAVEOS_SERVICE_CLASS_FS 5u
/* Writable ext4 on an exclusive RAM image or service disk, never root. */
#define DAVEOS_SERVICE_CLASS_EXT4 6u
#define DAVEOS_SERVICE_CLASS_RAMFB 7u
#define DAVEOS_SERVICE_CLASS_USB_STORAGE 8u
#define DAVEOS_SERVICE_CLASS_VIRTIO_BLK 9u
#define DAVEOS_SERVICE_CLASS_VIRTIO_SND 10u
#define DAVEOS_SERVICE_CLASS_LOOP 11u
#define DAVEOS_SERVICE_CLASS_VIRTIO_INPUT 12u
#define DAVEOS_SVCBENCH_PATH "/dev/svcbench"
#define DAVEOS_SVCBENCH_RDEV (240u << 20)
#define DAVEOS_SVCBENCH_MAX 65536u

#define DAVEOS_SERVICE_TRANSPORT_DEFAULT 0u /* the class's own choice */
#define DAVEOS_SERVICE_TRANSPORT_SUBSPACE 1u
#define DAVEOS_SERVICE_TRANSPORT_PIPE 2u

/* Includes Phaser metadata for all reachable types, the caller, and the
 * selected body (e.g. a nested socket address or a 255-byte component).
 * Payload bytes begin at this offset on both transports. */
#define DAVEOS_SERVICE_PAYLOAD_OFFSET 2048u

/* ServiceRequest::version and ServiceReply::version. */
#define DAVEOS_SERVICE_VERSION 6u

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
/* NETNIC endpoint ioctls (Phase D2). ANNOUNCE registers the NIC as a kernel
 * NetDevice; DMA_ADDR writes the physical address of a slot or DMA buffer the
 * driver owns into a descriptor or register, so a correct driver never needs
 * one. This is not isolation: the driver can also write its rings and
 * registers directly, and without an IOMMU that reaches all of memory. It is
 * trusted like a kernel module, and binding needs the same capability. Both
 * fail with EIO once revoked. DMA_ADDR also accepts DMA buffers from the
 * virtio block, sound and input classes, never NIC slots from those classes. */
#define DAVEOS_SERVICE_IOC_NIC_ANNOUNCE 0x5310u
#define DAVEOS_SERVICE_IOC_NIC_DMA_ADDR 0x5311u
/* Claim a pending FsMount source once (read-only for FS, read/write for
 * EXT4). Takes a uint64_t request_id pointer; returns a close-on-exec fd. */
#define DAVEOS_SERVICE_IOC_MOUNT_FD 0x5320u
/* Exclusive ext4 block grant: select the pending request whose cgroup
 * should be charged for backing I/O. Takes a uint64_t request_id pointer. */
#define DAVEOS_SERVICE_IOC_VOLUME_REQUEST 0x5321u
/* VIRTIO_BLK endpoint ioctl: announce a probed block device. */
#define DAVEOS_SERVICE_IOC_BLK_ANNOUNCE 0x5360u
/* VIRTIO_INPUT only. One input_abi.h event, without a caller-supplied
 * timestamp. A HID down (1) or repeat (2) can carry translated tty bytes.
 * Repeats do not generate additional physical key presses. */
#define DAVEOS_SERVICE_IOC_INPUT_EVENT 0x5370u
struct DaveosServiceInput {
  uint16_t type;
  uint16_t code;
  int32_t value;
  uint8_t text_len;
  char text[12];
};

#define DAVEOS_BLK_READ 1u
#define DAVEOS_BLK_WRITE 2u
#define DAVEOS_BLK_FLUSH 3u
#define DAVEOS_BLK_MAX_IO 65536u
#define DAVEOS_BLK_FLAG_RO 1u
#define DAVEOS_BLK_FLAG_FLUSH 2u

/* LOOP uses DriverIo with one object per attachment. ATTACH grants a
 * private MOUNT_FD. DETACH closes it before replying; Release also closes
 * it on cancelled attach or teardown. Data uses the BLK operations above. */
#define DAVEOS_LOOP_ATTACH 4u
#define DAVEOS_LOOP_DETACH 5u

struct DaveosServiceBlkAnnounce {
  uint32_t sectors;
  uint32_t flags;
};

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

/* NIC kinds for DaveosServiceNicAnnounce. */
#define DAVEOS_NIC_KIND_VIRTIO 1u /* virtio-net: 12-byte header before RX frames */
#define DAVEOS_NIC_KIND_GENET 2u  /* BCM GENET: 2-byte pad before RX frames */

/* Raw-frame channel slot layout shared by both NIC kinds:
 *  - RX channel (driver publishes): the payload is the DMA buffer exactly
 *    as the device wrote it, header/pad included; the message length is
 *    the used length. The kernel strips the kind's prefix, copies the
 *    frame out, and only then parses it.
 *  - TX channel (kernel publishes): bytes [0,16) are headroom for the
 *    driver's device header, the Ethernet frame follows at offset 16.
 * DAVEOS_NIC_TX_HEADROOM is that 16. */
#define DAVEOS_NIC_TX_HEADROOM 16u
#define DAVEOS_NIC_SLOT_SIZE 2048u

/* Register this endpoint's NIC with the kernel stack. The name must be
 * free (EBUSY otherwise); registration lasts until the endpoint dies. */
struct DaveosServiceNicAnnounce {
  uint32_t kind; /* DAVEOS_NIC_KIND_* */
  uint32_t mtu;  /* in: maximum frame bytes the driver accepts (0 = 1500) */
  char name[16]; /* in: interface name, NUL-terminated within 16 bytes */
  uint8_t mac[6];     /* in: station address */
  uint8_t reserved[2];
};

/* Physical-address sources for DaveosServiceNicDmaAddr. The slot forms
 * require the slot to be currently leased (RX) or published-and-held (TX)
 * in the raw-frame channels; anything else is EINVAL. */
#define DAVEOS_NIC_ADDR_SRC_RX_SLOT 0u
#define DAVEOS_NIC_ADDR_SRC_TX_SLOT 1u
#define DAVEOS_NIC_ADDR_SRC_DMA 2u /* src_id is a DMA_ALLOC handle */
/* Destinations. */
#define DAVEOS_NIC_ADDR_DST_DMA 0u  /* u64 at |dst_id| handle + |dst_off| */
#define DAVEOS_NIC_ADDR_DST_MMIO 1u /* 32-bit slice of a grant register */
/* Writes ((src_addr + src_off) >> shift) (masked to 32 bits) for MMIO
 * destinations; |shift| must be 0 or 32. */
struct DaveosServiceNicDmaAddr {
  uint32_t src_kind; /* DAVEOS_NIC_ADDR_SRC_* */
  uint32_t src_id;   /* slot index, or DMA handle for SRC_DMA */
  uint32_t src_off;  /* byte offset within the slot payload / DMA buffer */
  uint32_t dst_kind; /* DAVEOS_NIC_ADDR_DST_* */
  uint32_t dst_id;   /* DMA handle (DST_DMA) or MMIO grant (DST_MMIO) */
  uint32_t dst_off;  /* byte offset in the DMA buffer / grant */
  uint32_t shift;    /* MMIO destinations: 0 (low word) or 32 (high word) */
  uint32_t reserved;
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
  /* NET and NETNIC only (-1 fds otherwise). NET uses tcp_service.h:
   * driver publishes outgoing TCP segments on rx_frames and receives
   * incoming segments on tx_frames. NETNIC: raw Ethernet frames, no
   * Phaser headers. rx_frames the driver publishes after DMA completes
   * into leased slots; tx_frames the kernel publishes for the driver to
   * DMA from (frame at DAVEOS_NIC_TX_HEADROOM). Both use the same slot
   * protocol as requests/replies. */
  struct DaveosServiceChannel rx_frames;
  struct DaveosServiceChannel tx_frames;
};

struct DaveosServiceStats {
  uint64_t completed; /* replies that finished a call */
  uint64_t stale;     /* no such request: cancelled, answered or forged */
  uint64_t malformed; /* not a valid reply to the request it names */
  uint64_t corrupt;   /* slots that broke the channel protocol */
};
