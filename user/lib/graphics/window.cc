// SPDX-License-Identifier: Apache-2.0

#include "window.h"

#include <sys/mman.h>

#include <cstdio>
#include <unistd.h>

namespace graphics {

Window::~Window() { close(); }

bool Window::open(const char* title, int width, int height) {
  close();
  if (width <= 0 || height <= 0) {
    return false;
  }
  canvas_ = Canvas(width, height);
  if (!canvas_.ok()) {
    return false;
  }
  if (!wm_.connect("graphics")) {
    return false;
  }
  id_ = wm_.create_window(title != nullptr ? title : "graphics",
                          static_cast<uint32_t>(width),
                          static_cast<uint32_t>(height));
  if (id_ == 0) {
    return false;
  }
  std::snprintf(shm_name_, sizeof(shm_name_), "/davewm-gfx-%u", id_);
  shm_bytes_ =
      static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
  if (!davewm::make_shm_buffer(shm_name_, shm_bytes_, &shm_fd_, &shm_) ||
      !wm_.set_buffer(id_, shm_name_, static_cast<uint32_t>(width),
                      static_cast<uint32_t>(height),
                      static_cast<uint32_t>(width) * 4u)) {
    close();
    return false;
  }
  open_ = true;
  return true;
}

bool Window::set_icon(const uint32_t* pixels, uint32_t w, uint32_t h) {
  if (!open_ || id_ == 0) {
    return false;
  }
  return wm_.set_icon(id_, pixels, w, h);
}

bool Window::present() {
  if (!open_ || shm_ == nullptr) {
    return false;
  }
  canvas_.swap_buffers();
  canvas_.blit_front(reinterpret_cast<uint32_t*>(shm_), canvas_.width() * 4);
  return wm_.damage_all(id_);
}

bool Window::next_event(davewm::Event* out, bool wait) {
  if (!open_) {
    return false;
  }
  if (!wm_.next_event(out, wait)) {
    return false;
  }
  if (out != nullptr && out->kind == davewm::Event::Kind::Close) {
    open_ = false;
  }
  return true;
}

void Window::close() {
  if (id_ != 0) {
    (void)wm_.destroy_window(id_);
    id_ = 0;
  }
  if (shm_ != nullptr) {
    (void)munmap(shm_, shm_bytes_);
    shm_ = nullptr;
    shm_bytes_ = 0;
  }
  if (shm_fd_ >= 0) {
    ::close(shm_fd_);
    shm_fd_ = -1;
  }
  if (shm_name_[0] != '\0') {
    // make_shm_buffer leaves the name for the compositor; unlink on close.
    (void)shm_unlink(shm_name_);
    shm_name_[0] = '\0';
  }
  open_ = false;
}

}  // namespace graphics
