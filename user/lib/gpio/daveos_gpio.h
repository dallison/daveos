#pragma once

/*
 * C API for /dev/gpiochip0 (gpio.ko). Open the chip, configure lines, and
 * read or write levels. Returns 0 on success and -1 with errno set on error.
 * On DaveOS: #include <daveos_gpio.h> and cc -dynamic … -lgpio.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct daveos_gpio daveos_gpio;

/* |path| NULL or empty means "/dev/gpiochip0". */
daveos_gpio* daveos_gpio_open(const char* path);
void daveos_gpio_close(daveos_gpio* g);

int daveos_gpio_lines(const daveos_gpio* g);
/* Nonzero when the chip is BCM2711 MMIO rather than the soft emulator. */
int daveos_gpio_is_hardware(const daveos_gpio* g);

/* pull: 0 = none, 1 = up, 2 = down. */
int daveos_gpio_set_input(daveos_gpio* g, unsigned line, int pull);
int daveos_gpio_set_output(daveos_gpio* g, unsigned line, int initial_high);
int daveos_gpio_write(daveos_gpio* g, unsigned line, int value);
int daveos_gpio_read(daveos_gpio* g, unsigned line);

#ifdef __cplusplus
}
#endif
