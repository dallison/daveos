#pragma once

/*
 * SPI character-device ABI for /dev/spidevB.C (spi.ko).
 *
 * Device number is (major << 20) | minor. Major 153 is the Linux spidev
 * major. /dev/spidev0.0 is minor 0 (SPI0, chip select 0).
 *
 * Mode, bits-per-word, and speed ioctls use the Linux spidev numbers.
 * DAVEOS_SPI_IOC_MESSAGE(n) is SPI_IOC_MESSAGE(n) for an array of n
 * DaveosSpiTransfer records (32 bytes each). A null tx or rx pointer
 * clocks zeros or discards the received bytes.
 */

#include <stdint.h>

#define DAVEOS_SPI_MAJOR 153u
#define DAVEOS_SPI_RDEV(minor) \
  (((DAVEOS_SPI_MAJOR) << 20) | ((minor) & 0xfffffu))

#define DAVEOS_SPI_CPHA 0x01u
#define DAVEOS_SPI_CPOL 0x02u

#define DAVEOS_SPI_IOC_WR_MODE 0x40016b01u
#define DAVEOS_SPI_IOC_RD_MODE 0x80016b01u
#define DAVEOS_SPI_IOC_WR_BITS 0x40016b03u
#define DAVEOS_SPI_IOC_RD_BITS 0x80016b03u
#define DAVEOS_SPI_IOC_WR_SPEED 0x40046b04u
#define DAVEOS_SPI_IOC_RD_SPEED 0x80046b04u
#define DAVEOS_SPI_IOC_MESSAGE(n) \
  (0x40000000u | ((((n) * 32u) & 0x3fffu) << 16) | (0x6bu << 8))

#define DAVEOS_SPI_GET_INFO 0x6b20u
#define DAVEOS_SPI_FLAG_HARDWARE 0x1u

#define DAVEOS_SPI_MAX_MSGS 8u
#define DAVEOS_SPI_MAX_LEN 512u

struct DaveosSpiTransfer {
  uint64_t tx_buf;
  uint64_t rx_buf;
  uint32_t len;
  uint32_t speed_hz;
  uint16_t delay_usecs;
  uint8_t bits_per_word;
  uint8_t cs_change;
  uint8_t tx_nbits;
  uint8_t rx_nbits;
  uint8_t word_delay_usecs;
  uint8_t pad;
};

struct DaveosSpiInfo {
  uint32_t flags;
  uint32_t bus;
  uint32_t cs;
};
