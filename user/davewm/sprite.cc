// SPDX-License-Identifier: Apache-2.0
// Port of the BBC Mode 1 encoder in c_compiler/games/sprites.py.
//
// Each pixel is two bits. Pixel p (0 = leftmost) stores its high colour bit
// in bit (7-p) and its low colour bit in bit (3-p). A row of those bytes is
// then stored column-major: byte_rows[r][c] becomes data[c * height + r].
// '.' = 0, 'G' = 1, 'R' = 2, 'W' = 3. Width is a multiple of 4.

#include "sprite.h"

#include <cstring>
#include <vector>

namespace davewm {
namespace {

constexpr int kSprite = 16;

constexpr uint32_t kPalette[4] = {
    0x00101820,  // black interior
    0x0030c060,  // green
    0x00e04040,  // red
    0x00f0f4f8,  // white
};

constexpr int colour_of(char ch) {
  switch (ch) {
    case 'G':
      return 1;
    case 'R':
      return 2;
    case 'W':
      return 3;
    default:
      return 0;
  }
}

constexpr bool width16(const char* row) {
  int n = 0;
  while (row[n] != '\0') {
    n++;
  }
  return n == kSprite;
}

template <size_t N>
constexpr bool art16(const char* const (&rows)[N]) {
  if (N != kSprite) {
    return false;
  }
  for (size_t i = 0; i < N; i++) {
    if (!width16(rows[i])) {
      return false;
    }
  }
  return true;
}

// Start menu: a white frame and a 3×3 tile grid, the bottom row coloured.
constexpr const char* kStartArt[kSprite] = {
    "WWWWWWWWWWWWWWWW", "W..............W", "W.WWW..WWW..WWW.",
    "W.WWW..WWW..WWW.", "W.WWW..WWW..WWW.", "W..............W",
    "W.WWW..WWW..WWW.", "W.WWW..WWW..WWW.", "W.WWW..WWW..WWW.",
    "W..............W", "W.RRR..GGG..WWW.", "W.RRR..GGG..WWW.",
    "W.RRR..GGG..WWW.", "W..............W", "W..............W",
    "WWWWWWWWWWWWWWWW",
};

// Terminal: title-bar lamps, a dark screen, a green prompt, and a cursor.
constexpr const char* kTerminalArt[kSprite] = {
    "WWWWWWWWWWWWWWWW", "WGG..GG..GG..GGW", "WWWWWWWWWWWWWWWW",
    "W..............W", "W..............W", "W.G............W",
    "W..G...........W", "W.GGG..........W", "W..............W",
    "W.WW...........W", "W..............W", "W..............W",
    "W..............W", "W..............W", "W..............W",
    "WWWWWWWWWWWWWWWW",
};

static_assert(art16(kStartArt));
static_assert(art16(kTerminalArt));

std::vector<uint8_t> encode_mode1(const char* const* rows, int height,
                                  int width) {
  const int groups = width / 4;
  std::vector<uint8_t> row_bytes(static_cast<size_t>(height * groups));
  for (int r = 0; r < height; r++) {
    const char* line = rows[r];
    for (int g = 0; g < groups; g++) {
      uint8_t value = 0;
      for (int p = 0; p < 4; p++) {
        const int c = colour_of(line[g * 4 + p]);
        value |= static_cast<uint8_t>(((c >> 1) & 1) << (7 - p));
        value |= static_cast<uint8_t>((c & 1) << (3 - p));
      }
      row_bytes[static_cast<size_t>(r * groups + g)] = value;
    }
  }
  std::vector<uint8_t> out;
  out.reserve(row_bytes.size());
  for (int g = 0; g < groups; g++) {
    for (int r = 0; r < height; r++) {
      out.push_back(row_bytes[static_cast<size_t>(r * groups + g)]);
    }
  }
  return out;
}

const std::vector<uint8_t>& start_bytes() {
  static const std::vector<uint8_t> bytes =
      encode_mode1(kStartArt, kSprite, kSprite);
  return bytes;
}

const std::vector<uint8_t>& terminal_bytes() {
  static const std::vector<uint8_t> bytes =
      encode_mode1(kTerminalArt, kSprite, kSprite);
  return bytes;
}

}  // namespace

void blit_mode1(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                const uint8_t* column_major, int width, int height, int scale,
                const uint32_t palette[4], int scr_w, int scr_h) {
  if (column_major == nullptr || scale < 1 || width < 4 || height < 1) {
    return;
  }
  for (int sy = 0; sy < height; sy++) {
    for (int sx = 0; sx < width; sx++) {
      const int group = sx / 4;
      const int p = sx % 4;
      const uint8_t byte =
          column_major[static_cast<size_t>(group * height + sy)];
      const int high = (byte >> (7 - p)) & 1;
      const int low = (byte >> (3 - p)) & 1;
      const uint32_t color = palette[(high << 1) | low];
      for (int py = 0; py < scale; py++) {
        for (int px = 0; px < scale; px++) {
          const int dx = x + sx * scale + px;
          const int dy = y + sy * scale + py;
          if (dx < 0 || dy < 0 || dx >= scr_w || dy >= scr_h) {
            continue;
          }
          std::memcpy(pix.data() + static_cast<size_t>(dy) * stride +
                          static_cast<size_t>(dx) * 4,
                      &color, 4);
        }
      }
    }
  }
}

void blit_start_sprite(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                       int scale, int scr_w, int scr_h) {
  blit_mode1(pix, stride, x, y, start_bytes().data(), kSprite, kSprite, scale,
             kPalette, scr_w, scr_h);
}

void blit_terminal_sprite(std::span<uint8_t> pix, uint32_t stride, int x,
                          int y, int scale, int scr_w, int scr_h) {
  blit_mode1(pix, stride, x, y, terminal_bytes().data(), kSprite, kSprite,
             scale, kPalette, scr_w, scr_h);
}

}  // namespace davewm
