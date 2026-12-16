#pragma once

/*
 * I2C character-device ABI for /dev/i2c-N (i2c.ko).
 *
 * Device number is (major << 20) | minor. Major 89 is the Linux i2c-dev
 * major. /dev/i2c-1 is minor 1, the Pi header bus (GPIO 2/3).
 *
 * DAVEOS_I2C_SLAVE takes the 7-bit address in the ioctl argument itself.
 * DAVEOS_I2C_RDWR takes a pointer to DaveosI2cRdwr. DAVEOS_I2C_FUNCS writes
 * a functionality word through the pointer in the argument.
 * A plain read or write uses the address set by DAVEOS_I2C_SLAVE.
 */

#include <stdint.h>

#define DAVEOS_I2C_MAJOR 89u
#define DAVEOS_I2C_RDEV(minor) \
  (((DAVEOS_I2C_MAJOR) << 20) | ((minor) & 0xfffffu))

#define DAVEOS_I2C_SLAVE 0x0703u
#define DAVEOS_I2C_FUNCS 0x0705u
#define DAVEOS_I2C_RDWR 0x0707u

#define DAVEOS_I2C_M_RD 0x0001u
#define DAVEOS_I2C_FUNC_I2C 0x00000001u
/* Set when the bus is the in-module EEPROM rather than BSC1. */
#define DAVEOS_I2C_FUNC_EMUL 0x80000000u

#define DAVEOS_I2C_MAX_MSGS 8u
#define DAVEOS_I2C_MAX_LEN 512u

struct DaveosI2cMsg {
  uint16_t addr;
  uint16_t flags;
  uint16_t len;
  uint16_t pad;
  uint64_t buf; /* user pointer */
};

struct DaveosI2cRdwr {
  uint64_t msgs; /* user pointer to DaveosI2cMsg[nmsgs] */
  uint32_t nmsgs;
  uint32_t pad;
};
