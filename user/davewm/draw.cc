// SPDX-License-Identifier: Apache-2.0

#include "draw.h"

#include "font_ui.h"
#include "sprite.h"

#include <algorithm>
#include <cstring>

namespace davewm {

namespace {

inline uint32_t blend_pixel(uint32_t bg, uint32_t fg, uint8_t a) {
  if (a == 0) {
    return bg;
  }
  if (a == 255) {
    return fg;
  }
  const uint32_t rb_bg = bg & 0x00ff00ffu;
  const uint32_t g_bg = bg & 0x0000ff00u;
  const uint32_t rb_fg = fg & 0x00ff00ffu;
  const uint32_t g_fg = fg & 0x0000ff00u;
  const uint32_t inv = 256u - a;
  const uint32_t rb = ((rb_fg * a + rb_bg * inv) >> 8) & 0x00ff00ffu;
  const uint32_t g = ((g_fg * a + g_bg * inv) >> 8) & 0x0000ff00u;
  return rb | g;
}

}  // namespace

void put_glyph(std::span<uint8_t> pix, uint32_t stride, int x, int y, char ch,
               uint32_t fg) {
  const uint8_t* g = ui_glyph(ch);
  const int max_x = static_cast<int>(stride / 4u);
  for (int py = 0; py < kUiFontH; py++) {
    const int yy = y + py;
    if (yy < 0) {
      continue;
    }
    const size_t row_off = static_cast<size_t>(yy) * stride;
    if (row_off + stride > pix.size()) {
      break;
    }
    auto* row32 = reinterpret_cast<uint32_t*>(pix.data() + row_off);
    const uint8_t* grow = g + py * kUiFontW;
    for (int px = 0; px < kUiFontW; px++) {
      const uint8_t a = grow[px];
      if (a == 0) {
        continue;
      }
      const int xx = x + px;
      if (xx < 0 || xx >= max_x) {
        continue;
      }
      row32[xx] = blend_pixel(row32[xx], fg, a);
    }
  }
}

void draw_text(std::span<uint8_t> pix, uint32_t stride, int x, int y,
               std::string_view s, uint32_t fg) {
  for (size_t i = 0; i < s.size(); i++) {
    put_glyph(pix, stride, x + static_cast<int>(i) * kUiFontW, y, s[i], fg);
  }
}

void put_glyph_scaled(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      char ch, uint32_t fg, int scale) {
  // The native 10x20 anti-aliased UI font is already larger and sharper than
  // doubled 8x8, so render it natively for scale <= 2.
  if (scale <= 2) {
    put_glyph(pix, stride, x, y, ch, fg);
    return;
  }
  const int s = scale / 2;
  const uint8_t* g = ui_glyph(ch);
  const int max_x = static_cast<int>(stride / 4u);
  for (int py = 0; py < kUiFontH; py++) {
    const uint8_t* grow = g + py * kUiFontW;
    for (int sy = 0; sy < s; sy++) {
      const int yy = y + py * s + sy;
      if (yy < 0) {
        continue;
      }
      const size_t row_off = static_cast<size_t>(yy) * stride;
      if (row_off + stride > pix.size()) {
        break;
      }
      auto* row32 = reinterpret_cast<uint32_t*>(pix.data() + row_off);
      for (int px = 0; px < kUiFontW; px++) {
        const uint8_t a = grow[px];
        if (a == 0) {
          continue;
        }
        for (int sx = 0; sx < s; sx++) {
          const int xx = x + px * s + sx;
          if (xx < 0 || xx >= max_x) {
            continue;
          }
          row32[xx] = blend_pixel(row32[xx], fg, a);
        }
      }
    }
  }
}

void draw_text_scaled(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      std::string_view s, uint32_t fg, int scale) {
  const int step = scale <= 2 ? kUiFontW : kUiFontW * (scale / 2);
  for (size_t i = 0; i < s.size(); i++) {
    put_glyph_scaled(pix, stride, x + static_cast<int>(i) * step, y, s[i], fg,
                     scale);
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

enum class DockArt { Start, Terminal, Window };

static void draw_dock_sprite(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      int size, int scr_w, int scr_h, DockArt art) {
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
  const Sprite& icon = art == DockArt::Terminal ? Sprite::dock_terminal()
                       : art == DockArt::Start  ? Sprite::dock_start()
                                                : Sprite::dock_window();
  icon.blit(pix, stride, ox, oy, scale, scr_w, scr_h);
}

void draw_terminal_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                        int size, int scr_w, int scr_h) {
  draw_dock_sprite(pix, stride, x, y, size, scr_w, scr_h, DockArt::Terminal);
}

void draw_start_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                     int size, int scr_w, int scr_h) {
  draw_dock_sprite(pix, stride, x, y, size, scr_w, scr_h, DockArt::Start);
}

void draw_window_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      int size, int scr_w, int scr_h) {
  draw_dock_sprite(pix, stride, x, y, size, scr_w, scr_h, DockArt::Window);
}

void draw_custom_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      int size, int scr_w, int scr_h, const uint32_t* pixels,
                      uint32_t iw, uint32_t ih) {
  constexpr uint32_t kPlate = 0x00182030;
  fill_rect(pix, stride, x, y, size, size, kPlate, scr_w, scr_h);
  if (pixels == nullptr || iw == 0 || ih == 0 || size < 1) {
    return;
  }
  const uint32_t src_max = iw > ih ? iw : ih;
  int scale = size / static_cast<int>(src_max);
  if (scale < 1) {
    scale = 1;
  }
  int drawn_w = static_cast<int>(iw) * scale;
  int drawn_h = static_cast<int>(ih) * scale;
  if (drawn_w > size) {
    drawn_w = size;
  }
  if (drawn_h > size) {
    drawn_h = size;
  }
  const int ox = x + (size - drawn_w) / 2;
  const int oy = y + (size - drawn_h) / 2;
  for (int dy = 0; dy < drawn_h; dy++) {
    const int dst_y = oy + dy;
    if (dst_y < 0 || dst_y >= scr_h) {
      continue;
    }
    const int sy = static_cast<int>((static_cast<uint32_t>(dy) * ih) /
                                    static_cast<uint32_t>(drawn_h));
    for (int dx = 0; dx < drawn_w; dx++) {
      const int dst_x = ox + dx;
      if (dst_x < 0 || dst_x >= scr_w) {
        continue;
      }
      const int sx = static_cast<int>((static_cast<uint32_t>(dx) * iw) /
                                      static_cast<uint32_t>(drawn_w));
      const uint32_t color =
          pixels[static_cast<size_t>(sy) * iw + static_cast<size_t>(sx)] &
          0x00ffffffu;
      const size_t off =
          static_cast<size_t>(dst_y) * stride + static_cast<size_t>(dst_x) * 4;
      if (off + 4 > pix.size()) {
        continue;
      }
      std::memcpy(pix.data() + off, &color, 4);
    }
  }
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
