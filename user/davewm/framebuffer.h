// SPDX-License-Identifier: Apache-2.0
// /dev/fb0 ownership: modeset, scene buffer, blits.

#pragma once

#include "result.h"
#include "unique_fd.h"

#include "fb_abi.h"

#include <cstdint>
#include <span>
#include <vector>

namespace davewm {

class Framebuffer {
 public:
  [[nodiscard]] static Result<Framebuffer> open();

  Framebuffer(Framebuffer&&) noexcept = default;
  Framebuffer& operator=(Framebuffer&&) noexcept = default;
  Framebuffer(const Framebuffer&) = delete;
  Framebuffer& operator=(const Framebuffer&) = delete;

  [[nodiscard]] int fd() const { return fd_.get(); }
  [[nodiscard]] const DaveosFbInfo& info() const { return info_; }
  [[nodiscard]] int width() const { return static_cast<int>(info_.width); }
  [[nodiscard]] int height() const { return static_cast<int>(info_.height); }
  [[nodiscard]] uint32_t stride() const { return info_.stride; }

  [[nodiscard]] std::span<uint8_t> scene() { return scene_; }
  [[nodiscard]] std::span<const uint8_t> scene() const { return scene_; }
  [[nodiscard]] std::span<uint8_t> cursor_patch() { return cursor_patch_; }

  [[nodiscard]] bool write_at(uint64_t off, const uint8_t* buf, size_t n);
  [[nodiscard]] bool blit_buffer(int x, int y, int w, int h,
                                 const uint8_t* src, uint32_t src_stride);
  void blit_rect(int x, int y, int w, int h);
  [[nodiscard]] bool write_full();

 private:
  Framebuffer() = default;

  UniqueFd fd_;
  DaveosFbInfo info_{};
  bool blit_ok_ = true;
  std::vector<uint8_t> scene_;
  std::vector<uint8_t> cursor_patch_;
};

}  // namespace davewm
