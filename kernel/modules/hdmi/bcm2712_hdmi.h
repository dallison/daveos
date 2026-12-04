#pragma once

/*
 * BCM2712 (Raspberry Pi 5) display pipeline.
 *
 * HDMI is on the SoC, not on the RP1. The soc node in bcm2712.dtsi is
 * soc@107c000000 with
 *
 *   ranges = <0x00000000  0x10 0x00000000  0x80000000>;
 *
 * so a child address 0x7c701400 is ARM physical 0x107c701400. The HVS node
 * is already written as a full physical address (hvs@107c580000).
 *
 * Scanout, once this driver programs it, is:
 *
 *   framebuffer in RAM
 *     -> HVS (one channel builds a display list and reads the pixels)
 *     -> pixel valve (timing)
 *     -> HDMI block (TMDS), with the PHY, DVP clock, CSC, packet RAM,
 *        and CEC as separate register ranges
 *
 * The firmware mailbox can already hand back the buffer it is scanning
 * out. Programming the HVS, the pixel valve, and the HDMI PHY is the
 * step that replaces that. The register bases live here so that step has
 * a place to go. Nothing in this header is written by the first cut.
 *
 * Sources: raspberrypi/linux arch/arm64/boot/dts/broadcom/bcm2712.dtsi
 * (hdmi@7c701400, hdmi@7c706400, pixelvalve@7c410000, hvs@107c580000,
 * mailbox@7c013880).
 */

#include <stdint.h>

/* Child address in the soc node, plus the 0x10_00000000 window. */
#define BCM2712_IO(child) (UINT64_C(0x1000000000) + (uint64_t)(child))

/* Property mailbox, channel 8. Same register layout as the BCM2835. */
#define BCM2712_MBOX_PHYS BCM2712_IO(0x7c013880u)
#define BCM2712_MBOX_SIZE 0x40u

#define BCM2712_HVS_PHYS UINT64_C(0x107c580000)
#define BCM2712_HVS_SIZE 0x1a000u

#define BCM2712_PV0_PHYS BCM2712_IO(0x7c410000u)
#define BCM2712_PV1_PHYS BCM2712_IO(0x7c411000u)
#define BCM2712_PV_SIZE 0x100u

/*
 * One HDMI connector. `hd` is the same physical address on both ports in
 * the published dts (a shared block, not a copy-paste of HDMI0's range
 * onto HDMI1's other blocks).
 */
struct Bcm2712HdmiPort {
  uint64_t hdmi;
  uint32_t hdmi_size;
  uint64_t dvp;
  uint32_t dvp_size;
  uint64_t phy;
  uint32_t phy_size;
  uint64_t rm;
  uint32_t rm_size;
  uint64_t packet;
  uint32_t packet_size;
  uint64_t metadata;
  uint32_t metadata_size;
  uint64_t csc;
  uint32_t csc_size;
  uint64_t cec;
  uint32_t cec_size;
  uint64_t hd;
  uint32_t hd_size;
  uint64_t pixel_valve;
};

#define BCM2712_HDMI0_INIT                                                     \
  {                                                                            \
    BCM2712_IO(0x7c701400u), 0x300u, BCM2712_IO(0x7c701000u), 0x200u,         \
    BCM2712_IO(0x7c701d00u), 0x300u, BCM2712_IO(0x7c702000u), 0x80u,          \
    BCM2712_IO(0x7c703800u), 0x200u, BCM2712_IO(0x7c704000u), 0x800u,         \
    BCM2712_IO(0x7c700100u), 0x80u, BCM2712_IO(0x7d510800u), 0x100u,          \
    BCM2712_IO(0x7c720000u), 0x100u, BCM2712_PV0_PHYS                         \
  }

#define BCM2712_HDMI1_INIT                                                     \
  {                                                                            \
    BCM2712_IO(0x7c706400u), 0x300u, BCM2712_IO(0x7c706000u), 0x200u,         \
    BCM2712_IO(0x7c706d00u), 0x300u, BCM2712_IO(0x7c707000u), 0x80u,          \
    BCM2712_IO(0x7c708800u), 0x200u, BCM2712_IO(0x7c709000u), 0x800u,         \
    BCM2712_IO(0x7c700180u), 0x80u, BCM2712_IO(0x7d511000u), 0x100u,          \
    BCM2712_IO(0x7c720000u), 0x100u, BCM2712_PV1_PHYS                         \
  }
