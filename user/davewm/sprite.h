// SPDX-License-Identifier: Apache-2.0
// BBC Micro Mode 1 sprites, blitted into an XRGB8888 buffer.

#pragma once

#include <cstdint>
#include <span>

namespace davewm {

// Mode 1 art is 4 pixels per byte, stored column-major (one byte-column is
// `height` bytes). Colour indices are 0..3. Index 0 is drawn, not skipped.
void blit_mode1(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                const uint8_t* column_major, int width, int height, int scale,
                const uint32_t palette[4], int scr_w, int scr_h);

void blit_start_sprite(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                       int scale, int scr_w, int scr_h);

void blit_terminal_sprite(std::span<uint8_t> pix, uint32_t stride, int x,
                          int y, int scale, int scr_w, int scr_h);

}  // namespace davewm
