// SPDX-License-Identifier: Apache-2.0

#include "window.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <utility>

namespace davewm {

Window::Window(Window&& other) noexcept
    : id(other.id),
      client_id(other.client_id),
      title(std::move(other.title)),
      x(other.x),
      y(other.y),
      w(other.w),
      h(other.h),
      minimized(other.minimized),
      fullscreen(other.fullscreen),
      undecorated(other.undecorated),
      popup(other.popup),
      icon_kind(other.icon_kind),
      icon_w(other.icon_w),
      icon_h(other.icon_h),
      icon_pixels(std::move(other.icon_pixels)),
      saved_x(other.saved_x),
      saved_y(other.saved_y),
      saved_w(other.saved_w),
      saved_h(other.saved_h),
      pixels(other.pixels),
      bytes(other.bytes),
      stride(other.stride),
      buf_w(other.buf_w),
      buf_h(other.buf_h),
      shm_path(std::move(other.shm_path)),
      shm_fd_(std::move(other.shm_fd_)) {
  other.pixels = nullptr;
  other.bytes = 0;
  other.client_id = 0;
  other.minimized = false;
  other.icon_w = 0;
  other.icon_h = 0;
}

Window& Window::operator=(Window&& other) noexcept {
  if (this != &other) {
    clear_buffer();
    if (!shm_path.empty()) {
      (void)::shm_unlink(shm_path.c_str());
    }
    id = other.id;
    client_id = other.client_id;
    title = std::move(other.title);
    x = other.x;
    y = other.y;
    w = other.w;
    h = other.h;
    minimized = other.minimized;
    fullscreen = other.fullscreen;
    undecorated = other.undecorated;
    popup = other.popup;
    icon_kind = other.icon_kind;
    icon_w = other.icon_w;
    icon_h = other.icon_h;
    icon_pixels = std::move(other.icon_pixels);
    saved_x = other.saved_x;
    saved_y = other.saved_y;
    saved_w = other.saved_w;
    saved_h = other.saved_h;
    pixels = other.pixels;
    bytes = other.bytes;
    stride = other.stride;
    buf_w = other.buf_w;
    buf_h = other.buf_h;
    shm_path = std::move(other.shm_path);
    shm_fd_ = std::move(other.shm_fd_);
    other.pixels = nullptr;
    other.bytes = 0;
    other.client_id = 0;
    other.minimized = false;
    other.icon_w = 0;
    other.icon_h = 0;
  }
  return *this;
}

Window::~Window() {
  clear_buffer();
  if (!shm_path.empty()) {
    (void)::shm_unlink(shm_path.c_str());
    shm_path.clear();
  }
}

void Window::clear_buffer() {
  if (pixels != nullptr) {
    munmap(pixels, bytes);
    pixels = nullptr;
    bytes = 0;
  }
  shm_fd_.reset();
  buf_w = 0;
  buf_h = 0;
  stride = 0;
}

bool Window::map_buffer(const std::string& shm_path, uint32_t width,
                        uint32_t height, uint32_t stride_bytes) {
  clear_buffer();
  UniqueFd fd(::shm_open(shm_path.c_str(), O_RDONLY, 0));
  if (!fd) {
    return false;
  }
  const size_t nbytes = static_cast<size_t>(stride_bytes) * height;
  void* p = mmap(nullptr, nbytes, PROT_READ, MAP_SHARED, fd.get(), 0);
  if (p == MAP_FAILED) {
    return false;
  }
  shm_fd_ = std::move(fd);
  pixels = static_cast<uint8_t*>(p);
  bytes = nbytes;
  stride = stride_bytes;
  buf_w = width;
  buf_h = height;
  this->shm_path = shm_path;
  return true;
}

bool Window::contains(int px, int py) const {
  return px >= x && px < x + static_cast<int>(w) && py >= y &&
         py < y + outer_h();
}

HitRegion Window::hit_test(int px, int py) const {
  if (minimized || !contains(px, py)) {
    return HitRegion::None;
  }
  if (fullscreen || undecorated || popup) {
    return HitRegion::Content;
  }
  const int btn_y = y + (kTitleH - kCloseSize) / 2;
  const int close_x = x + static_cast<int>(w) - kCloseSize - kTitleBtnGap;
  if (px >= close_x && px < close_x + kCloseSize && py >= btn_y &&
      py < btn_y + kCloseSize) {
    return HitRegion::Close;
  }
  const int min_x = close_x - kTitleBtnGap - kCloseSize;
  if (px >= min_x && px < min_x + kCloseSize && py >= btn_y &&
      py < btn_y + kCloseSize) {
    return HitRegion::Minimize;
  }
  if (py < y + kTitleH) {
    return HitRegion::Title;
  }
  // Bottom-right resize grip (content corner).
  if (px >= x + static_cast<int>(w) - kResizeHandle &&
      px < x + static_cast<int>(w) &&
      py >= y + kTitleH + static_cast<int>(h) - kResizeHandle &&
      py < y + kTitleH + static_cast<int>(h)) {
    return HitRegion::Resize;
  }
  return HitRegion::Content;
}

}  // namespace davewm
