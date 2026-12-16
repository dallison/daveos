#pragma once

/*
 * C API for /dev/i2c-1 (i2c.ko). Addresses are 7-bit. Returns 0 or a
 * positive byte count on success, and -1 with errno set on error.
 * On DaveOS: #include <daveos_i2c.h> and cc -dynamic … -li2c.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct daveos_i2c daveos_i2c;

/* |path| NULL or empty means "/dev/i2c-1". */
daveos_i2c* daveos_i2c_open(const char* path);
void daveos_i2c_close(daveos_i2c* bus);

int daveos_i2c_set_addr(daveos_i2c* bus, unsigned addr);
int daveos_i2c_is_hardware(const daveos_i2c* bus);
int daveos_i2c_write(daveos_i2c* bus, const void* buf, size_t len);
int daveos_i2c_read(daveos_i2c* bus, void* buf, size_t len);
/* One write message, then one read message. */
int daveos_i2c_write_read(daveos_i2c* bus, const void* wbuf, size_t wlen,
                          void* rbuf, size_t rlen);

#ifdef __cplusplus
}
#endif
