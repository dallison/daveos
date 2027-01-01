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

  ~Framebuffer();
  Framebuffer(Framebuffer&& other) noexcept;
  Framebuffer& operator=(Framebuffer&& other) noexcept;
  Framebuffer(const Framebuffer&) = delete;
  Framebuffer& operator=(const Framebuffer&) = delete;

  [[nodiscard]] int fd() const { return fd_.get(); }
  [[nodiscard]] const DaveosFbInfo& info() const { return info_; }
  [[nodiscard]] int width() const { return static_cast<int>(info_.width); }
  [[nodiscard]] int height() const { return static_cast<int>(info_.height); }
  [[nodiscard]] uint32_t stride() const { return info_.stride; }

  [[nodiscard]] std::span<uint8_t> scene() {
    return shm_ptr_ != nullptr ? std::span<uint8_t>(shm_ptr_, shm_size_)
                               : std::span<uint8_t>(scene_);
  }
  [[nodiscard]] std::span<const uint8_t> scene() const {
    return shm_ptr_ != nullptr ? std::span<const uint8_t>(shm_ptr_, shm_size_)
                               : std::span<const uint8_t>(scene_);
  }
  [[nodiscard]] std::span<uint8_t> cursor_patch() { return cursor_patch_; }

  [[nodiscard]] bool write_at(uint64_t off, const uint8_t* buf, size_t n);
  [[nodiscard]] bool blit_buffer(int x, int y, int w, int h,
                                 const uint8_t* src, uint32_t src_stride);
  void blit_rect(int x, int y, int w, int h);
  [[nodiscard]] bool write_full();

  /* True when scene() is the display service's own surface. Anything drawn
   * there, the pointer included, stays until it is drawn over. */
  [[nodiscard]] bool scene_shared() const { return shm_ptr_ != nullptr; }

 private:
  Framebuffer() = default;
  void unmap_shm();
  [[nodiscard]] bool present_rect(int x, int y, int w, int h);

  UniqueFd fd_;
  DaveosFbInfo info_{};
  bool blit_ok_ = true;
  uint8_t* shm_ptr_ = nullptr;
  size_t shm_size_ = 0;
  std::vector<uint8_t> scene_;
  std::vector<uint8_t> cursor_patch_;
};

}  // namespace davewm
