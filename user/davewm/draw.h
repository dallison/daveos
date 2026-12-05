// SPDX-License-Identifier: Apache-2.0
// 8x8 glyphs and rectangle fills into an XRGB8888 buffer.

#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace davewm {

void put_glyph(std::span<uint8_t> pix, uint32_t stride, int x, int y, char ch,
               uint32_t fg);
void draw_text(std::span<uint8_t> pix, uint32_t stride, int x, int y,
               std::string_view s, uint32_t fg);
void put_glyph_scaled(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      char ch, uint32_t fg, int scale);
void draw_text_scaled(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      std::string_view s, uint32_t fg, int scale);
void fill_rect(std::span<uint8_t> pix, uint32_t stride, int x, int y, int w,
               int h, uint32_t color, int scr_w, int scr_h);

// Rudimentary terminal app icon (window chrome + prompt) at |x|,|y|.
void draw_terminal_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                        int size, int scr_w, int scr_h);

// Start-menu style icon (3×3 tile grid) at |x|,|y|.
void draw_start_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                     int size, int scr_w, int scr_h);

// Classic NW-pointing arrow. Logical art is 12×19; drawn at |kCursorScale|.
constexpr int kCursorArtW = 12;
constexpr int kCursorArtH = 19;
constexpr int kCursorScale = 2;
constexpr int kCursorW = kCursorArtW * kCursorScale;
constexpr int kCursorH = kCursorArtH * kCursorScale;

// Composite the arrow onto |dst| (already holding the underlay). Hot spot is
// the tip at (0,0). Clips to |dst_w|×|dst_h|; |stride| is bytes/row of |dst|.
void blit_cursor_arrow(std::span<uint8_t> dst, uint32_t stride, int dst_w,
                       int dst_h);

}  // namespace davewm
