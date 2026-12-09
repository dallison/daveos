// SPDX-License-Identifier: Apache-2.0

#include "draw.h"

#include "font8x8_basic.h"
#include "sprite.h"

#include <algorithm>
#include <cstring>

namespace davewm {

void put_glyph(std::span<uint8_t> pix, uint32_t stride, int x, int y, char ch,
               uint32_t fg) {
  if (ch < 0 || ch >= 128) {
    ch = '?';
  }
  for (int py = 0; py < 8; py++) {
    uint8_t row = font8x8_basic[static_cast<unsigned char>(ch)][py];
    for (int px = 0; px < 8; px++) {
      if (((row >> px) & 1) == 0) {
        continue;
      }
      const int xx = x + px;
      const int yy = y + py;
      if (xx < 0 || yy < 0) {
        continue;
      }
      const size_t off =
          static_cast<size_t>(yy) * stride + static_cast<size_t>(xx) * 4;
      if (off + 4 > pix.size()) {
        continue;
      }
      std::memcpy(pix.data() + off, &fg, 4);
    }
  }
}

void draw_text(std::span<uint8_t> pix, uint32_t stride, int x, int y,
               std::string_view s, uint32_t fg) {
  for (size_t i = 0; i < s.size(); i++) {
    put_glyph(pix, stride, x + static_cast<int>(i) * 8, y, s[i], fg);
  }
}

void put_glyph_scaled(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      char ch, uint32_t fg, int scale) {
  if (ch < 0 || ch >= 128) {
    ch = '?';
  }
  for (int py = 0; py < 8; py++) {
    uint8_t row = font8x8_basic[static_cast<unsigned char>(ch)][py];
    for (int px = 0; px < 8; px++) {
      if (((row >> px) & 1) == 0) {
        continue;
      }
      for (int sy = 0; sy < scale; sy++) {
        for (int sx = 0; sx < scale; sx++) {
          const int xx = x + px * scale + sx;
          const int yy = y + py * scale + sy;
          if (xx < 0 || yy < 0) {
            continue;
          }
          const size_t off =
              static_cast<size_t>(yy) * stride + static_cast<size_t>(xx) * 4;
          if (off + 4 > pix.size()) {
            continue;
          }
          std::memcpy(pix.data() + off, &fg, 4);
        }
      }
    }
  }
}

void draw_text_scaled(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      std::string_view s, uint32_t fg, int scale) {
  for (size_t i = 0; i < s.size(); i++) {
    put_glyph_scaled(pix, stride, x + static_cast<int>(i) * 8 * scale, y, s[i],
                     fg, scale);
  }
}

void fill_rect(std::span<uint8_t> pix, uint32_t stride, int x, int y, int w,
               int h, uint32_t color, int scr_w, int scr_h) {
  if (w <= 0 || h <= 0) {
    return;
  }
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > scr_w) {
    w = scr_w - x;
  }
  if (y + h > scr_h) {
    h = scr_h - y;
  }
  if (w <= 0 || h <= 0) {
    return;
  }
  uint8_t* row0 =
      pix.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
  auto* p = reinterpret_cast<uint32_t*>(row0);
  for (int xx = 0; xx < w; xx++) {
    p[xx] = color;
  }
  const size_t row_bytes = static_cast<size_t>(w) * 4;
  for (int yy = 1; yy < h; yy++) {
    std::memcpy(pix.data() + static_cast<size_t>(y + yy) * stride +
                    static_cast<size_t>(x) * 4,
                row0, row_bytes);
  }
}

static void draw_dock_sprite(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      int size, int scr_w, int scr_h, bool terminal) {
  constexpr uint32_t kPlate = 0x00182030;
  constexpr int kArt = 16;
  fill_rect(pix, stride, x, y, size, size, kPlate, scr_w, scr_h);
  if (size < kArt) {
    return;
  }
  int scale = size / kArt;
  if (scale < 1) {
    scale = 1;
  }
  const int drawn = kArt * scale;
  const int ox = x + (size - drawn) / 2;
  const int oy = y + (size - drawn) / 2;
  const Sprite& icon = terminal ? Sprite::dock_terminal() : Sprite::dock_start();
  icon.blit(pix, stride, ox, oy, scale, scr_w, scr_h);
}

void draw_terminal_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                        int size, int scr_w, int scr_h) {
  draw_dock_sprite(pix, stride, x, y, size, scr_w, scr_h, true);
}

void draw_start_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                     int size, int scr_w, int scr_h) {
  draw_dock_sprite(pix, stride, x, y, size, scr_w, scr_h, false);
}

static const Sprite& cursor_sprite(CursorKind kind) {
  switch (kind) {
    case CursorKind::Resize:
      return Sprite::resize_arrows();
    case CursorKind::Hand:
      return Sprite::hand();
    case CursorKind::Beam:
      return Sprite::beam();
    case CursorKind::Arrow:
      break;
  }
  return Sprite::arrow();
}

CursorMetrics cursor_metrics(CursorKind kind) {
  const Sprite& sprite = cursor_sprite(kind);
  CursorMetrics m;
  m.width = sprite.pixel_width();
  m.height = sprite.pixel_height();
  m.hot_x = sprite.hot_x() * sprite.scale();
  m.hot_y = sprite.hot_y() * sprite.scale();
  return m;
}

void blit_cursor(CursorKind kind, std::span<uint8_t> dst, uint32_t stride,
                 int dst_w, int dst_h, int origin_x, int origin_y) {
  cursor_sprite(kind).blit(dst, stride, origin_x, origin_y, 0, dst_w, dst_h);
}

}  // namespace davewm
