// SPDX-License-Identifier: Apache-2.0

#include "wire.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace xserver {

uint16_t read_u16(std::span<const uint8_t> p, bool swap) {
  uint16_t v = static_cast<uint16_t>(p[0] | (p[1] << 8));
  if (swap) {
    v = static_cast<uint16_t>((v << 8) | (v >> 8));
  }
  return v;
}

uint32_t read_u32(std::span<const uint8_t> p, bool swap) {
  uint32_t v = static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) |
                                    (p[3] << 24));
  if (swap) {
    v = ((v & 0xff) << 24) | ((v & 0xff00) << 8) | ((v >> 8) & 0xff00) |
        (v >> 24);
  }
  return v;
}

void write_u16(std::vector<uint8_t>* out, uint16_t v, bool swap) {
  if (swap) {
    out->push_back(static_cast<uint8_t>(v >> 8));
    out->push_back(static_cast<uint8_t>(v));
  } else {
    out->push_back(static_cast<uint8_t>(v));
    out->push_back(static_cast<uint8_t>(v >> 8));
  }
}

void write_u32(std::vector<uint8_t>* out, uint32_t v, bool swap) {
  if (swap) {
    out->push_back(static_cast<uint8_t>(v >> 24));
    out->push_back(static_cast<uint8_t>(v >> 16));
    out->push_back(static_cast<uint8_t>(v >> 8));
    out->push_back(static_cast<uint8_t>(v));
  } else {
    out->push_back(static_cast<uint8_t>(v));
    out->push_back(static_cast<uint8_t>(v >> 8));
    out->push_back(static_cast<uint8_t>(v >> 16));
    out->push_back(static_cast<uint8_t>(v >> 24));
  }
}

void pad4(std::vector<uint8_t>* out) {
  while ((out->size() & 3u) != 0) {
    out->push_back(0);
  }
}

bool write_all(int fd, std::span<const uint8_t> bytes) {
  size_t off = 0;
  while (off < bytes.size()) {
    const ssize_t n = write(fd, bytes.data() + off, bytes.size() - off);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        pollfd pfd{fd, POLLOUT, 0};
        if (poll(&pfd, 1, 50) < 0 && errno != EINTR) {
          return false;
        }
        continue;
      }
      return false;
    }
    if (n == 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

void set_nonblock(int fd) {
  const int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) {
    (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  }
}

}  // namespace xserver
