#pragma once

/*
 * Framebuffer ioctl ABI for /dev/fbN (ramfbd on QEMU and Pi 4 service
 * boots, hdmi.ko on non-service and safety boots).
 *
 * The device number is (major << 20) | minor, the same encoding as mknod.
 * Major 29 is the Linux framebuffer major. /dev/fb0 is minor 0.
 *
 * Pixels are addressed as a byte stream: offset = y * stride + x * (bpp / 8).
 * lseek works. The service starts at 640x480 on QEMU and selects a mode
 * from firmware and EDID on Pi 4. Its stride is width * 4 rounded up to
 * 64 bytes, independent of the firmware's scanout pitch.
 *
 * DAVEOS_FB_XRGB8888 is a little-endian pixel: byte 0 is blue, byte 3 is
 * unused. A stored uint32 of 0x00RRGGBB is that order.
 */

#include <stdint.h>

#define DAVEOS_FB_MAJOR 29u
#define DAVEOS_FB_RDEV(minor) (((DAVEOS_FB_MAJOR) << 20) | ((minor) & 0xfffffu))

#define DAVEOS_FB_XRGB8888 1u /* little-endian B,G,R,X */
#define DAVEOS_FB_XBGR8888 2u /* little-endian R,G,B,X */
#define DAVEOS_FB_RGB565 3u   /* reported when the firmware scanout is 16-bit */

/* Devicetree says this machine is a BCM2712 (Raspberry Pi 5). */
#define DAVEOS_FB_FLAG_BCM2712 1u
/* Devicetree says this machine is a BCM2711 (Raspberry Pi 4). HDMI0 only. */
#define DAVEOS_FB_FLAG_BCM2711 16u
/* The VideoCore property mailbox answered. */
#define DAVEOS_FB_FLAG_MAILBOX 2u
/* Writes update a live scanout. */
#define DAVEOS_FB_FLAG_SCANOUT 4u
/* The scanout is the QEMU ramfb buffer (fw_cfg "etc/ramfb"), shown in the
 * host window. Also sets DAVEOS_FB_FLAG_SCANOUT. */
#define DAVEOS_FB_FLAG_RAMFB 8u

#define DAVEOS_FBIOGET_INFO 0x4680u
#define DAVEOS_FBIOSET_MODE 0x4681u
#define DAVEOS_FBIOFILL 0x4682u
#define DAVEOS_FBIOBLIT 0x4683u
#define DAVEOS_FBIOGET_SHM 0x4684u
#define DAVEOS_FBIOPRESENT 0x4685u

struct DaveosFbInfo {
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t bpp;
  uint32_t format;
  uint32_t size; /* stride * height, the byte length lseek can address */
  uint32_t port; /* 0 = HDMI0, 1 = HDMI1 */
  uint32_t flags;
  /* Monitor size from the firmware. Both are 0 when the mailbox has not
   * reported one. They can differ from width/height while modeset is still
   * the memory surface. */
  uint32_t display_width;
  uint32_t display_height;
};

struct DaveosFbMode {
  uint32_t width;
  uint32_t height;
  uint32_t refresh_millihz; /* 60000 = 60 Hz; 0 leaves the timing alone */
  uint32_t format;          /* 0 keeps the current format */
  uint32_t port;
};

struct DaveosFbFill {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;
  uint32_t color; /* native pixel; for XRGB8888, 0x00RRGGBB */
};

/* Blit a 32-bit rectangle directly from userspace memory into /dev/fb0. */
struct DaveosFbBlit {
  uint64_t src;        /* userspace address of row 0, pixel 0 of source rect */
  uint32_t src_stride; /* bytes per row in source buffer */
  int32_t x;           /* destination x on /dev/fb0 */
  int32_t y;           /* destination y on /dev/fb0 */
  int32_t width;       /* rectangle width in pixels */
  int32_t height;      /* rectangle height in pixels */
};

/* Shared memory surface backing /dev/fb0 for zero-copy compositing. */
struct DaveosFbShm {
  char name[64]; /* NUL-terminated shm_open() name for the current mode */
  uint32_t size; /* byte length of the shared surface */
};

/* Flush a rectangle already written into the shared surface to the scanout. */
struct DaveosFbPresent {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;
};
