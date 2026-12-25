// SPDX-License-Identifier: Apache-2.0
// CPU pixel buffer for an X window or pixmap.

#pragma once

#include <cstdint>
#include <vector>

namespace xserver {

class Surface {
 public:
  void reset(int w, int h, uint32_t fill, int depth = 24);
  void put_pixel(int x, int y, uint32_t color);
  [[nodiscard]] uint32_t get_pixel(int x, int y) const;
  void fill_rect(int x, int y, int w, int h, uint32_t color);
  void draw_glyph(int x, int y, unsigned char ch, uint32_t fg, uint32_t bg,
                  bool opaque);
  void draw_text(int x, int y, const char* s, int n, uint32_t fg, uint32_t bg,
                 bool opaque);

  [[nodiscard]] int width() const { return w_; }
  [[nodiscard]] int height() const { return h_; }
  [[nodiscard]] int depth() const { return depth_; }
  void set_depth(int depth) { depth_ = depth; }
  [[nodiscard]] bool empty() const { return px_.empty(); }
  [[nodiscard]] const std::vector<uint32_t>& pixels() const { return px_; }
  std::vector<uint32_t>& pixels() { return px_; }

 private:
  int w_ = 0;
  int h_ = 0;
  int depth_ = 24;
  std::vector<uint32_t> px_;
};

}  // namespace xserver
