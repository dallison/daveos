// SPDX-License-Identifier: Apache-2.0

#include "surface.h"

#include "font6x13.h"

namespace xserver {

void Surface::reset(int w, int h, uint32_t fill, int depth) {
  w_ = w < 1 ? 1 : w;
  h_ = h < 1 ? 1 : h;
  depth_ = depth;
  px_.assign(static_cast<size_t>(w_) * static_cast<size_t>(h_), fill);
}

void Surface::put_pixel(int x, int y, uint32_t color) {
  if (x < 0 || y < 0 || x >= w_ || y >= h_) {
    return;
  }
  px_[static_cast<size_t>(y) * static_cast<size_t>(w_) + static_cast<size_t>(x)] =
      color | 0xff000000u;
}

uint32_t Surface::get_pixel(int x, int y) const {
  if (x < 0 || y < 0 || x >= w_ || y >= h_) {
    return 0;
  }
  return px_[static_cast<size_t>(y) * static_cast<size_t>(w_) +
             static_cast<size_t>(x)];
}

void Surface::fill_rect(int x, int y, int w, int h, uint32_t color) {
  if (w <= 0 || h <= 0) {
    return;
  }
  const int x0 = x < 0 ? 0 : x;
  const int y0 = y < 0 ? 0 : y;
  int x1 = x + w;
  int y1 = y + h;
  if (x1 > w_) {
    x1 = w_;
  }
  if (y1 > h_) {
    y1 = h_;
  }
  const uint32_t px = color | 0xff000000u;
  for (int yy = y0; yy < y1; yy++) {
    uint32_t* row = px_.data() + static_cast<size_t>(yy) * static_cast<size_t>(w_);
    for (int xx = x0; xx < x1; xx++) {
      row[xx] = px;
    }
  }
}

void Surface::draw_glyph(int x, int y, unsigned char ch, uint32_t fg,
                         uint32_t bg, bool opaque) {
  if (ch >= 128) {
    ch = '?';
  }
  for (int row = 0; row < kFontH; row++) {
    const uint8_t bits = kFont6x13[ch][row];
    for (int col = 0; col < kFontW; col++) {
      const bool on = (bits & (1u << col)) != 0;
      if (on) {
        put_pixel(x + col, y + row, fg);
      } else if (opaque) {
        put_pixel(x + col, y + row, bg);
      }
    }
  }
}

void Surface::draw_text(int x, int y, const char* s, int n, uint32_t fg,
                        uint32_t bg, bool opaque) {
  const int top = y - 10;
  for (int i = 0; i < n; i++) {
    draw_glyph(x + i * kFontW, top, static_cast<unsigned char>(s[i]), fg, bg,
               opaque);
  }
}

}  // namespace xserver
