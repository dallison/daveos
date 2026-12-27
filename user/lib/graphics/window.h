// SPDX-License-Identifier: Apache-2.0
// davewm window that presents a double-buffered graphics::Canvas.

#pragma once

#include "davewm_client.h"

#include <graphics>

#include <cstddef>
#include <cstdint>

namespace graphics {

class Window {
 public:
  Window() = default;
  ~Window();

  Window(const Window&) = delete;
  Window& operator=(const Window&) = delete;

  // Connect to davewm and open a window of |width| by |height| pixels.
  bool open(const char* title, int width, int height);

  // Dock task icon: |w|×|h| XRGB8888 pixels, at most 32×32.
  bool set_icon(const uint32_t* pixels, uint32_t w, uint32_t h);

  [[nodiscard]] bool is_open() const { return open_; }
  [[nodiscard]] Canvas& canvas() { return canvas_; }
  [[nodiscard]] const Canvas& canvas() const { return canvas_; }

  // Swap the canvas buffers, copy the front buffer into the window, and
  // tell davewm to paint it.
  bool present();

  // Wait for the next window event.  Returns false when the window closed
  // or the connection dropped.  Close events also mark the window closed.
  bool next_event(davewm::Event* out, bool wait);

  void close();

 private:
  davewm::Client wm_;
  Canvas canvas_;
  uint32_t id_ = 0;
  int shm_fd_ = -1;
  uint8_t* shm_ = nullptr;
  size_t shm_bytes_ = 0;
  char shm_name_[64]{};
  bool open_ = false;
};

}  // namespace graphics
