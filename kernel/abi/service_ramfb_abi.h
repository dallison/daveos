#pragma once

#include <stdint.h>

/* Private to the display service endpoint, not /dev/fb0. No MMIO, physical
 * address, mailbox request, DMA descriptor or fw_cfg selector crosses it. */
#define DAVEOS_SERVICE_IOC_RAMFB_PROBE 0x5340u     /* returns a value below */
#define DAVEOS_SERVICE_IOC_RAMFB_CONFIGURE 0x5341u /* DaveosRamfbConfig */
#define DAVEOS_SERVICE_IOC_RAMFB_UPLOAD 0x5342u    /* DaveosRamfbUpload */
#define DAVEOS_SERVICE_IOC_RAMFB_ANNOUNCE 0x5343u  /* publish /dev/fb0 */
#define DAVEOS_SERVICE_IOC_HDMI_PANEL 0x5344u      /* Pi 4: DaveosHdmiPanel */
#define DAVEOS_SERVICE_IOC_RAMFB_UPLOAD_RECT 0x5345u /* DaveosRamfbUploadRect */

#define DAVEOS_RAMFB_HEADLESS 0
#define DAVEOS_RAMFB_MEMORY 1
#define DAVEOS_RAMFB_SCANOUT 2
#define DAVEOS_RAMFB_HDMI 3

/* HDMI_PANEL returns 1 if the firmware answered, 0 for a memory-only
 * display. Missing dimensions and EDID blocks are zero. On Pi CONFIGURE
 * returns SCANOUT or MEMORY; the surface stride is independent of VC pitch. */
struct DaveosHdmiPanel {
  uint32_t width, height;
  uint8_t edid[2][128];
};

#define DAVEOS_RAMFB_MAX_WIDTH 4096u
#define DAVEOS_RAMFB_MAX_HEIGHT 2160u

struct DaveosRamfbConfig {
  uint32_t width;
  uint32_t height;
  uint32_t stride;
};

struct DaveosRamfbUpload {
  uint64_t src;
  uint32_t offset;
  uint32_t bytes;
};

struct DaveosRamfbUploadRect {
  uint64_t src;
  uint32_t src_stride;
  uint32_t x;
  uint32_t y;
  uint32_t width;
  uint32_t height;
};

/* DriverIo.op uses the public FBIO* numbers for ioctls. SET_MODE and FILL
 * carry the fixed-size ABI struct as a payload. BLIT has x/y/w/h in arg0..3
 * and tightly packed rows, never a pointer into a client's address space. */
#define DAVEOS_RAMFB_READ 1u
#define DAVEOS_RAMFB_WRITE 2u
