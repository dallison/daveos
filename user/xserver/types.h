// SPDX-License-Identifier: Apache-2.0
// X11 resource objects owned by the server.

#pragma once

#include "proto.h"
#include "surface.h"
#include "unique_fd.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace xserver {

struct Property {
  uint32_t type = 0;
  uint8_t format = 8;
  std::vector<uint8_t> data;
};

struct Window {
  uint32_t id = 0;
  uint32_t parent = 0;
  uint32_t client = 0;
  int x = 0;
  int y = 0;
  int w = 1;
  int h = 1;
  int border = 0;
  int depth = 24;
  bool mapped = false;
  bool override_redirect = false;
  bool input_only = false;
  uint32_t bg = 0x00c0c0c0;
  uint32_t event_mask = 0;
  uint32_t colormap = kColormap;
  uint32_t davewm_id = 0;
  std::string shm_name;
  std::vector<uint32_t> children;
  std::unordered_map<uint32_t, Property> props;
  Surface bits;
};

struct Pixmap {
  uint32_t id = 0;
  Surface bits;
};

struct Gc {
  uint32_t id = 0;
  uint32_t fg = 0;
  uint32_t bg = 0x00ffffff;
  uint32_t font = kDefaultFont;
  int function = 3;  // GXcopy
};

class Client {
 public:
  Client(UniqueFd fd, uint32_t id_base)
      : fd_(std::move(fd)), id_base_(id_base) {}

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  Client(Client&&) noexcept = default;
  Client& operator=(Client&&) noexcept = default;

  [[nodiscard]] int fd() const { return fd_.get(); }
  [[nodiscard]] bool alive() const { return static_cast<bool>(fd_); }
  void close() { fd_.reset(); }

  [[nodiscard]] bool setup_done() const { return setup_done_; }
  void set_setup_done() { setup_done_ = true; }
  [[nodiscard]] bool swap() const { return swap_; }
  void set_swap(bool swap) { swap_ = swap; }
  [[nodiscard]] uint16_t seq() const { return seq_; }
  void bump_seq() { ++seq_; }
  [[nodiscard]] uint32_t id_base() const { return id_base_; }
  [[nodiscard]] uint32_t id_mask() const { return id_mask_; }
  [[nodiscard]] int draws_this_frame() const { return draws_this_frame_; }
  void reset_draws() { draws_this_frame_ = 0; }
  void note_draw() { ++draws_this_frame_; }
  std::vector<uint8_t>& in() { return in_; }
  [[nodiscard]] const std::vector<uint8_t>& in() const { return in_; }

 private:
  UniqueFd fd_;
  bool setup_done_ = false;
  bool swap_ = false;
  uint16_t seq_ = 0;
  uint32_t id_base_ = 0;
  uint32_t id_mask_ = kIdMask;
  int draws_this_frame_ = 0;
  std::vector<uint8_t> in_;
};

}  // namespace xserver
