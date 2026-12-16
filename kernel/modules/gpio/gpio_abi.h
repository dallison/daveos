#pragma once

/*
 * GPIO character-device ABI for /dev/gpiochipN (gpio.ko).
 *
 * Device number is (major << 20) | minor, the same encoding as mknod.
 * Major 254 matches the Linux gpiochip major. /dev/gpiochip0 is minor 0.
 *
 * Lines are numbered from 0. A uint64_t mask bit N selects line N
 * (chips larger than 64 lines are not exposed by this ABI yet).
 */

#include <stdint.h>

#define DAVEOS_GPIO_MAJOR 254u
#define DAVEOS_GPIO_RDEV(minor) \
  (((DAVEOS_GPIO_MAJOR) << 20) | ((minor) & 0xfffffu))

/* Chip / line capability bits in DaveosGpioChipInfo::flags. */
#define DAVEOS_GPIO_CHIP_HARDWARE 0x1u /* BCM2711 MMIO; else soft (QEMU) */

/* Line configuration flags for DaveosGpioConfig::flags. */
#define DAVEOS_GPIO_LINE_INPUT 0x1u
#define DAVEOS_GPIO_LINE_OUTPUT 0x2u
#define DAVEOS_GPIO_LINE_PULL_NONE 0x4u
#define DAVEOS_GPIO_LINE_PULL_UP 0x8u
#define DAVEOS_GPIO_LINE_PULL_DOWN 0x10u
#define DAVEOS_GPIO_LINE_INIT_HIGH 0x20u
#define DAVEOS_GPIO_LINE_INIT_LOW 0x40u

#define DAVEOS_GPIO_GET_CHIPINFO 0x4701u
#define DAVEOS_GPIO_SET_CONFIG 0x4702u
#define DAVEOS_GPIO_GET_VALUES 0x4703u
#define DAVEOS_GPIO_SET_VALUES 0x4704u

struct DaveosGpioChipInfo {
  char name[32];
  char label[32];
  uint32_t lines;
  uint32_t flags;
};

struct DaveosGpioConfig {
  uint32_t offset; /* line number */
  uint32_t flags;  /* DAVEOS_GPIO_LINE_* */
};

/* |mask| selects lines; |bits| carries levels for those lines. */
struct DaveosGpioValues {
  uint64_t mask;
  uint64_t bits;
};
