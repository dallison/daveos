#pragma once

#include <stdint.h>

/* USB_STORAGE endpoint only. The kernel selects and exclusively claims the
 * first 08/06/50 interface until endpoint shutdown. No USB addresses, DMA
 * mappings, arbitrary control requests or handles cross this boundary. */
#define DAVEOS_SERVICE_IOC_USB_CLAIM 0x5350u
#define DAVEOS_SERVICE_IOC_USB_BULK 0x5351u
#define DAVEOS_SERVICE_IOC_USB_ANNOUNCE 0x5352u

#define DAVEOS_USB_SECTOR_SIZE 512u
#define DAVEOS_USB_BULK_MAX 32768u

typedef struct DaveosUsbBulk {
  uint64_t buffer;
  uint32_t size;
  uint32_t in; /* 1: device to driver; 0: driver to device */
} DaveosUsbBulk;

/* Include sector zero so registration need not call back into the driver
 * before it has entered its request loop. */
typedef struct DaveosUsbAnnounce {
  uint32_t sectors;
  uint8_t mbr[DAVEOS_USB_SECTOR_SIZE];
} DaveosUsbAnnounce;

/* DriverIo: offset and size in bytes, both sector aligned. WRITE carries
 * exactly size payload bytes, READ returns them. FLUSH has neither. */
#define DAVEOS_USB_READ 1u
#define DAVEOS_USB_WRITE 2u
#define DAVEOS_USB_FLUSH 3u
