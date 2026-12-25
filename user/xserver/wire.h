// SPDX-License-Identifier: Apache-2.0
// Little/big-endian helpers for X11 request and reply buffers.

#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace xserver {

[[nodiscard]] uint16_t read_u16(std::span<const uint8_t> p, bool swap);
[[nodiscard]] uint32_t read_u32(std::span<const uint8_t> p, bool swap);
void write_u16(std::vector<uint8_t>* out, uint16_t v, bool swap);
void write_u32(std::vector<uint8_t>* out, uint32_t v, bool swap);
void pad4(std::vector<uint8_t>* out);
[[nodiscard]] bool write_all(int fd, std::span<const uint8_t> bytes);
void set_nonblock(int fd);

}  // namespace xserver
