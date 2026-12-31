#pragma once

#include <stdint.h>

/*
 * BCM2711 HDMI0 MAI playback, published as /dev/pcm0 after firmware
 * scanout starts. No-op on machines that are not a Pi 4.
 */

[[nodiscard]] bool hdmi_pcm_start(uint32_t pixel_clock_hz);
void hdmi_pcm_stop();

extern "C" {
int daveos_hdmi_pcm_start(uint32_t pixel_clock_hz);
void daveos_hdmi_pcm_stop(void);
}
