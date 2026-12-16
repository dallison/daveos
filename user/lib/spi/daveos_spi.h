#pragma once

/*
 * C API for /dev/spidev0.0 (spi.ko). A transfer is full duplex: |tx| bytes
 * are clocked out and |rx| receives the same number of bytes. Either
 * pointer may be NULL. Returns the byte count, or -1 with errno set.
 * On DaveOS: #include <daveos_spi.h> and cc -dynamic … -lspi.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct daveos_spi daveos_spi;

/* |path| NULL or empty means "/dev/spidev0.0". */
daveos_spi* daveos_spi_open(const char* path);
void daveos_spi_close(daveos_spi* bus);

int daveos_spi_set_mode(daveos_spi* bus, unsigned mode);
int daveos_spi_set_speed(daveos_spi* bus, unsigned hz);
int daveos_spi_transfer(daveos_spi* bus, const void* tx, void* rx, size_t len);
/* Nonzero when the bus is BCM2711 SPI0 rather than the loopback emulator. */
int daveos_spi_is_hardware(const daveos_spi* bus);

#ifdef __cplusplus
}
#endif
