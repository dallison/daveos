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

// Dock icons. Each is a 16×16 Mode 1 sprite scaled into |size|.
void draw_terminal_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                        int size, int scr_w, int scr_h);
void draw_start_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                     int size, int scr_w, int scr_h);
void draw_window_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      int size, int scr_w, int scr_h);
// Nearest-neighbor scale of |iw|×|ih| XRGB8888 pixels into the dock plate.
void draw_custom_icon(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                      int size, int scr_w, int scr_h, const uint32_t* pixels,
                      uint32_t iw, uint32_t ih);

// Pointer sprites. Anti-aliased 1:1 premultiplied ARGB8888 bitmaps with soft
// drop shadows. The patch buffer is tall enough for the largest one.
enum class CursorKind { Arrow, Resize, Hand, Beam };

constexpr int kCursorPatchH = 64;

struct CursorMetrics {
  int width = 0;
  int height = 0;
  int hot_x = 0;
  int hot_y = 0;
};

[[nodiscard]] CursorMetrics cursor_metrics(CursorKind kind);

// Composite |kind| onto |dst|. Art pixel (0,0) lands at (|origin_x|,
// |origin_y|), which may be negative when the patch is clipped to the
// screen. |stride| is bytes/row of |dst|.
void blit_cursor(CursorKind kind, std::span<uint8_t> dst, uint32_t stride,
                 int dst_w, int dst_h, int origin_x, int origin_y);

}  // namespace davewm
