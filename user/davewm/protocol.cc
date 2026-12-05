// SPDX-License-Identifier: Apache-2.0

#include "protocol.h"

#include <cerrno>
#include <unistd.h>

namespace davewm {

bool write_all(int fd, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(fd, p, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (w == 0) {
      return false;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool read_all(int fd, char* p, size_t n) {
  while (n > 0) {
    ssize_t r = ::read(fd, p, n);
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (r == 0) {
      return false;
    }
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

bool recv_frame(int fd, std::string* out) {
  char hdr[4];
  if (!read_all(fd, hdr, 4)) {
    return false;
  }
  const uint32_t len =
      static_cast<uint8_t>(hdr[0]) |
      (static_cast<uint32_t>(static_cast<uint8_t>(hdr[1])) << 8) |
      (static_cast<uint32_t>(static_cast<uint8_t>(hdr[2])) << 16) |
      (static_cast<uint32_t>(static_cast<uint8_t>(hdr[3])) << 24);
  if (len == 0 || len > kMaxMsg) {
    return false;
  }
  out->assign(len, '\0');
  return read_all(fd, out->data(), len);
}

}  // namespace davewm
