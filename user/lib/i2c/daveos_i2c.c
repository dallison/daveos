#include "daveos_i2c.h"

#include "i2c_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct daveos_i2c {
  int fd;
  unsigned addr;
  int have_addr;
};

static int rdwr(daveos_i2c* bus, struct DaveosI2cMsg* msgs, unsigned nmsgs) {
  struct DaveosI2cRdwr rdwr;
  memset(&rdwr, 0, sizeof(rdwr));
  rdwr.msgs = (uint64_t)(uintptr_t)msgs;
  rdwr.nmsgs = nmsgs;
  if (ioctl(bus->fd, DAVEOS_I2C_RDWR, &rdwr) < 0) {
    return -1;
  }
  return 0;
}

daveos_i2c* daveos_i2c_open(const char* path) {
  const char* p = (path != NULL && path[0] != '\0') ? path : "/dev/i2c-1";
  int fd = open(p, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return NULL;
  }
  daveos_i2c* bus = (daveos_i2c*)malloc(sizeof(*bus));
  if (bus == NULL) {
    close(fd);
    errno = ENOMEM;
    return NULL;
  }
  bus->fd = fd;
  bus->addr = 0;
  bus->have_addr = 0;
  return bus;
}

void daveos_i2c_close(daveos_i2c* bus) {
  if (bus == NULL) {
    return;
  }
  if (bus->fd >= 0) {
    close(bus->fd);
  }
  free(bus);
}

int daveos_i2c_set_addr(daveos_i2c* bus, unsigned addr) {
  if (bus == NULL || addr > 0x7f) {
    errno = EINVAL;
    return -1;
  }
  if (ioctl(bus->fd, DAVEOS_I2C_SLAVE, (unsigned long)addr) != 0) {
    return -1;
  }
  bus->addr = addr;
  bus->have_addr = 1;
  return 0;
}

int daveos_i2c_is_hardware(const daveos_i2c* bus) {
  if (bus == NULL) {
    errno = EINVAL;
    return -1;
  }
  uint32_t funcs = 0;
  if (ioctl(bus->fd, DAVEOS_I2C_FUNCS, &funcs) != 0) {
    return -1;
  }
  return (funcs & DAVEOS_I2C_FUNC_EMUL) == 0;
}

int daveos_i2c_write(daveos_i2c* bus, const void* buf, size_t len) {
  if (bus == NULL || !bus->have_addr || buf == NULL || len == 0 ||
      len > DAVEOS_I2C_MAX_LEN) {
    errno = EINVAL;
    return -1;
  }
  struct DaveosI2cMsg msg;
  memset(&msg, 0, sizeof(msg));
  msg.addr = (uint16_t)bus->addr;
  msg.len = (uint16_t)len;
  msg.buf = (uint64_t)(uintptr_t)buf;
  if (rdwr(bus, &msg, 1) != 0) {
    return -1;
  }
  return (int)len;
}

int daveos_i2c_read(daveos_i2c* bus, void* buf, size_t len) {
  if (bus == NULL || !bus->have_addr || buf == NULL || len == 0 ||
      len > DAVEOS_I2C_MAX_LEN) {
    errno = EINVAL;
    return -1;
  }
  struct DaveosI2cMsg msg;
  memset(&msg, 0, sizeof(msg));
  msg.addr = (uint16_t)bus->addr;
  msg.flags = DAVEOS_I2C_M_RD;
  msg.len = (uint16_t)len;
  msg.buf = (uint64_t)(uintptr_t)buf;
  if (rdwr(bus, &msg, 1) != 0) {
    return -1;
  }
  return (int)len;
}

int daveos_i2c_write_read(daveos_i2c* bus, const void* wbuf, size_t wlen,
                          void* rbuf, size_t rlen) {
  if (bus == NULL || !bus->have_addr || wbuf == NULL || rbuf == NULL ||
      wlen == 0 || rlen == 0 || wlen > DAVEOS_I2C_MAX_LEN ||
      rlen > DAVEOS_I2C_MAX_LEN) {
    errno = EINVAL;
    return -1;
  }
  struct DaveosI2cMsg msgs[2];
  memset(msgs, 0, sizeof(msgs));
  msgs[0].addr = (uint16_t)bus->addr;
  msgs[0].len = (uint16_t)wlen;
  msgs[0].buf = (uint64_t)(uintptr_t)wbuf;
  msgs[1].addr = (uint16_t)bus->addr;
  msgs[1].flags = DAVEOS_I2C_M_RD;
  msgs[1].len = (uint16_t)rlen;
  msgs[1].buf = (uint64_t)(uintptr_t)rbuf;
  if (rdwr(bus, msgs, 2) != 0) {
    return -1;
  }
  return (int)rlen;
}
