#pragma once

/*
 * Userspace ABI for /dev/pcm0. Writes are interleaved signed 16-bit
 * little-endian frames. The default is 48000 Hz stereo.
 */

#include <stdint.h>

#define DAVEOS_PCM0_RDEV 28u

#define DAVEOS_PCM_FORMAT_S16LE 1u

#define DAVEOS_PCM_GET_PARAMS 0x4100u
#define DAVEOS_PCM_SET_PARAMS 0x4101u

struct DaveOsPcmParams {
  uint32_t rate;
  uint16_t channels;
  uint16_t format;
};
