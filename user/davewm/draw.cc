// SPDX-License-Identifier: Apache-2.0

#include "draw.h"

#include "font8x8_basic.h"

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

void draw_terminal_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                        int size, int scr_w, int scr_h) {
  constexpr uint32_t kFrame = 0x00c0c8d0;
  constexpr uint32_t kTitle = 0x00304868;
  constexpr uint32_t kBody = 0x00101828;
  constexpr uint32_t kPrompt = 0x00a0e080;
  if (size < 16) {
    return;
  }
  fill_rect(pix, stride, x, y, size, size, kFrame, scr_w, scr_h);
  const int inset = std::max(2, size / 16);
  fill_rect(pix, stride, x + inset, y + inset, size - 2 * inset,
            size - 2 * inset, kBody, scr_w, scr_h);
  const int title_h = std::max(4, size / 5);
  fill_rect(pix, stride, x + inset, y + inset, size - 2 * inset, title_h, kTitle,
            scr_w, scr_h);
  // Prompt: ">_" in the body.
  const int cell = std::max(1, (size - 2 * inset) / 8);
  const int px0 = x + inset + cell;
  const int py0 = y + inset + title_h + cell;
  // '>'
  fill_rect(pix, stride, px0, py0 + cell, cell, cell, kPrompt, scr_w, scr_h);
  fill_rect(pix, stride, px0 + cell, py0 + 2 * cell, cell, cell, kPrompt, scr_w,
            scr_h);
  fill_rect(pix, stride, px0, py0 + 3 * cell, cell, cell, kPrompt, scr_w,
            scr_h);
  // '_'
  fill_rect(pix, stride, px0 + 3 * cell, py0 + 3 * cell, 2 * cell, cell, kPrompt,
            scr_w, scr_h);
}

void draw_start_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                     int size, int scr_w, int scr_h) {
  constexpr uint32_t kBg = 0x00384858;
  constexpr uint32_t kTile = 0x00e8ecf0;
  fill_rect(pix, stride, x, y, size, size, kBg, scr_w, scr_h);
  const int gap = std::max(2, size / 12);
  const int tile = (size - 4 * gap) / 3;
  if (tile <= 0) {
    return;
  }
  for (int row = 0; row < 3; row++) {
    for (int col = 0; col < 3; col++) {
      const int tx = x + gap + col * (tile + gap);
      const int ty = y + gap + row * (tile + gap);
      fill_rect(pix, stride, tx, ty, tile, tile, kTile, scr_w, scr_h);
    }
  }
}

void blit_cursor_arrow(std::span<uint8_t> dst, uint32_t stride, int dst_w,
                       int dst_h) {
  // Classic left_ptr: '.' clear, '#' black outline, '@' white fill.
  // Tip at (0,0) is the hot spot.
  static constexpr const char* kArt[kCursorArtH] = {
      "#...........",  //
      "##..........",  //
      "#@#.........",  //
      "#@@#........",  //
      "#@@@#.......",  //
      "#@@@@#......",  //
      "#@@@@@#.....",  //
      "#@@@@@@#....",  //
      "#@@@@@@@#...",  //
      "#@@@@@@@@#..",  //
      "#@@@@@#####.",  //
      "#@@@@#......",  //
      "#@@@#.......",  //
      "#@@#........",  //
      "#@#.........",  //
      "##.#........",  //
      "#..#........",  //
      "....#.......",  //
      "....#.......",  //
  };
  constexpr uint32_t kOutline = 0x00000000;
  constexpr uint32_t kFill = 0x00ffffff;

  for (int ay = 0; ay < kCursorArtH; ay++) {
    for (int ax = 0; ax < kCursorArtW; ax++) {
      const char ch = kArt[ay][ax];
      if (ch == '.' || ch == '\0') {
        continue;
      }
      const uint32_t color = (ch == '#') ? kOutline : kFill;
      for (int sy = 0; sy < kCursorScale; sy++) {
        for (int sx = 0; sx < kCursorScale; sx++) {
          const int x = ax * kCursorScale + sx;
          const int y = ay * kCursorScale + sy;
          if (x < 0 || y < 0 || x >= dst_w || y >= dst_h) {
            continue;
          }
          std::memcpy(dst.data() + static_cast<size_t>(y) * stride +
                          static_cast<size_t>(x) * 4,
                      &color, 4);
        }
      }
    }
  }
}

}  // namespace davewm

