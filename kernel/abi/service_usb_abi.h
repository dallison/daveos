#pragma once

#include "partition_table.h"

#include <stdint.h>

/* USB_STORAGE endpoint only. 0x5350..0x5352 (kernel claim, bulk and raw
 * sector announcement) are retired. The driver owns the USB bus claim.
 * ANNOUNCE returns a positive disk ID used as ServiceRequest.object_id.
 * WITHDRAW takes that ID by value, not a pointer. A replacement disk on
 * the same endpoint must never receive I/O queued for its predecessor. */
#define DAVEOS_SERVICE_IOC_USB_ANNOUNCE 0x5353u
#define DAVEOS_SERVICE_IOC_USB_WITHDRAW 0x5354u

#define DAVEOS_USB_SECTOR_SIZE 512u
#define DAVEOS_USB_BULK_MAX 32768u

/* Include the initial table so registration need not call back into the driver
 * before it has entered its request loop. */
typedef struct DaveosUsbAnnounce {
  uint32_t sectors;
  DaveosPartitionTable partitions;
} DaveosUsbAnnounce;

/* DriverIo: offset and size in bytes, both sector aligned. WRITE carries
 * exactly size payload bytes, READ returns them. FLUSH has neither. */
#define DAVEOS_USB_READ 1u
#define DAVEOS_USB_WRITE 2u
#define DAVEOS_USB_FLUSH 3u
/* Offset zero; returns exactly one DaveosPartitionTable, not sector data. */
#define DAVEOS_USB_SCAN 4u
