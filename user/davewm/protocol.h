// SPDX-License-Identifier: Apache-2.0
// Length-prefixed Phaser frames on a unix stream.

#pragma once

#include "result.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace davewm {

constexpr uint32_t kProtoVersion = 1;
constexpr size_t kMaxMsg = 65536;
constexpr const char* kSockPath = "/run/davewm.sock";

[[nodiscard]] bool write_all(int fd, const char* p, size_t n);
[[nodiscard]] bool read_all(int fd, char* p, size_t n);

// SerializeToArray writes protobuf wire — length must be SerializedSize(),
// not ByteSizeLong() (native Phaser ZeroCopySize).
template <typename Msg>
[[nodiscard]] bool send_frame(int fd, const Msg& msg) {
  const size_t n = msg.SerializedSize();
  if (n == 0 || n > kMaxMsg) {
    return false;
  }
  std::string buf(n, '\0');
  if (!msg.SerializeToArray(buf.data(), buf.size())) {
    return false;
  }
  const uint32_t len = static_cast<uint32_t>(n);
  const char hdr[4] = {static_cast<char>(len & 0xff),
                       static_cast<char>((len >> 8) & 0xff),
                       static_cast<char>((len >> 16) & 0xff),
                       static_cast<char>((len >> 24) & 0xff)};
  return write_all(fd, hdr, 4) && write_all(fd, buf.data(), buf.size());
}

[[nodiscard]] bool recv_frame(int fd, std::string* out);

}  // namespace davewm
