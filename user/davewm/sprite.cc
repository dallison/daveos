// SPDX-License-Identifier: Apache-2.0

#include "sprite.h"

#include <cstring>

namespace davewm {
namespace {

constexpr uint32_t kPainted = 0x01000000;

constexpr int row_len(const char* s) {
  int n = 0;
  while (s[n] != '\0') {
    n++;
  }
  return n;
}

template <size_t N>
constexpr bool rows_sized(const char* const (&rows)[N], int width) {
  for (size_t i = 0; i < N; i++) {
    if (row_len(rows[i]) != width) {
      return false;
    }
  }
  return true;
}

constexpr Swatch kDockInk[] = {
    {'.', 0x00101820},
    {'G', 0x0030c060},
    {'R', 0x00e04040},
    {'W', 0x00f0f4f8},
};

constexpr Swatch kPointerInk[] = {
    {'#', 0x00000000},
    {'@', 0x00ffffff},
};

// Start menu: a white frame and a 3×3 tile grid, the bottom row coloured.
constexpr const char* kStartArt[] = {
    "WWWWWWWWWWWWWWWW", "W..............W", "W.WWW..WWW..WWW.",
    "W.WWW..WWW..WWW.", "W.WWW..WWW..WWW.", "W..............W",
    "W.WWW..WWW..WWW.", "W.WWW..WWW..WWW.", "W.WWW..WWW..WWW.",
    "W..............W", "W.RRR..GGG..WWW.", "W.RRR..GGG..WWW.",
    "W.RRR..GGG..WWW.", "W..............W", "W..............W",
    "WWWWWWWWWWWWWWWW",
};

// Terminal: title-bar lamps, a dark screen, a green prompt, and a cursor.
constexpr const char* kTerminalArt[] = {
    "WWWWWWWWWWWWWWWW", "WGG..GG..GG..GGW", "WWWWWWWWWWWWWWWW",
    "W..............W", "W..............W", "W.G............W",
    "W..G...........W", "W.GGG..........W", "W..............W",
    "W.WW...........W", "W..............W", "W..............W",
    "W..............W", "W..............W", "W..............W",
    "WWWWWWWWWWWWWWWW",
};

// Left pointer. Tip at (0,0) is the hot spot.
constexpr const char* kArrowArt[] = {
    "#.....................", "##....................", "#@#...................",
    "#@@#..................", "#@@@#.................", "#@@@@#................",
    "#@@@@@#...............", "#@@@@@@#..............", "#@@@@@@@#.............",
    "#@@@@@@@@#............", "#@@@@@@@@@#...........", "#@@@@@@@@@@#..........",
    "#@@@@@@@@@@@#.........", "#@@@@@@@@@@@@#........", "#@@@@@@@@@@@@@#.......",
    "#@@@@@@@@@@@@@@#......", "#@@@@@###########.....", "#@@@@@#...............",
    "#@@@@#................", "#@@@#.................", "#@@#..................",
    "#@#...................", "##....................", "#.....................",
};

// NW and SE arrow heads on a diagonal shaft. Hot spot is the center.
constexpr const char* kResizeArt[] = {
    "########...........", "#@@@@@#............", "#@@@@#.............",
    "#@@@#..............", "#@@#@#.............", "#@#.#@#............",
    "##...#@#...........", "#.....#@#..........", ".......#@#.........",
    "........#@#........", ".........#@#.......", "..........#@#.....#",
    "...........#@#...##", "............#@#.#@#", ".............#@#@@#",
    "..............#@@@#", ".............#@@@@#", "............#@@@@@#",
    "...........########",
};

// Pointing hand. Hot spot is the fingertip.
constexpr const char* kHandArt[] = {
    "........#...........", ".......#@#..........", ".......#@#..........",
    ".......#@#..........", ".......#@#..........", ".......#@#..........",
    ".......#@#####......", ".......#@#@@@#......", "...####@#@@@#.......",
    "..#@@@@@@@@@#.......", ".#@@@@@@@@@@@#......", ".#@@@@@@@@@@@#......",
    ".#@@@@@@@@@@@#......", ".#@@@@@@@@@@@##.....", "..#@@@@@@@@@@#......",
    "...#@@@@@@@@#.......", "....#@@@@@@#........", ".....#@@@@#.........",
    "......#@@#..........", ".......##...........",
};

// Text caret: a thin I with a top bar and a tail. Hot spot is mid-stem.
constexpr const char* kBeamArt[] = {
    "###############", "#@@@@@@@@@@@@@#", "###############", "......#@#......",
    "......#@#......", "......#@#......", "......#@#......", "......#@#......",
    "......#@#......", "......#@#......", "......#@#......", "......#@#......",
    "......#@#......", "......#@#......", "......#@#......", "......#@#......",
    "......#@#......", "......#@#......", "###############", "#@@@@@@@@@@@@@#",
    "###############",
};

static_assert(rows_sized(kStartArt, 16));
static_assert(rows_sized(kTerminalArt, 16));
static_assert(rows_sized(kArrowArt, 22));
static_assert(rows_sized(kResizeArt, 19));
static_assert(rows_sized(kHandArt, 20));
static_assert(rows_sized(kBeamArt, 15));

std::span<const char* const> rows_of(const char* const* rows, size_t n) {
  return std::span<const char* const>(rows, n);
}

}  // namespace

Sprite::Sprite(std::span<const char* const> rows, std::span<const Swatch> swatches,
               char transparent, int hot_x, int hot_y, int scale)
    : hot_x_(hot_x), hot_y_(hot_y), scale_(scale < 1 ? 1 : scale) {
  if (rows.empty() || rows[0] == nullptr) {
    return;
  }
  height_ = static_cast<int>(rows.size());
  width_ = row_len(rows[0]);
  pixels_.assign(static_cast<size_t>(width_ * height_), 0);
  for (int y = 0; y < height_; y++) {
    const char* row = rows[static_cast<size_t>(y)];
    for (int x = 0; x < width_; x++) {
      const char ch = row[x];
      if (ch == transparent || ch == '\0') {
        continue;
      }
      uint32_t color = 0;
      for (const Swatch& sw : swatches) {
        if (sw.ch == ch) {
          color = sw.color;
          break;
        }
      }
      pixels_[static_cast<size_t>(y * width_ + x)] = kPainted | (color & 0x00ffffff);
    }
  }
}

void Sprite::blit(std::span<uint8_t> pix, uint32_t stride, int x, int y,
                  int scale, int clip_w, int clip_h) const {
  if (scale <= 0) {
    scale = scale_;
  }
  if (scale < 1 || width_ < 1 || height_ < 1 || pix.empty()) {
    return;
  }
  for (int sy = 0; sy < height_; sy++) {
    for (int sx = 0; sx < width_; sx++) {
      const uint32_t sample =
          pixels_[static_cast<size_t>(sy * width_ + sx)];
      if ((sample & kPainted) == 0) {
        continue;
      }
      const uint32_t color = sample & 0x00ffffff;
      for (int py = 0; py < scale; py++) {
        for (int px = 0; px < scale; px++) {
          const int dx = x + sx * scale + px;
          const int dy = y + sy * scale + py;
          if (dx < 0 || dy < 0 || dx >= clip_w || dy >= clip_h) {
            continue;
          }
          const size_t off = static_cast<size_t>(dy) * stride +
                             static_cast<size_t>(dx) * 4;
          if (off + 4 > pix.size()) {
            continue;
          }
          std::memcpy(pix.data() + off, &color, 4);
        }
      }
    }
  }
}

const Sprite& Sprite::dock_start() {
  static const Sprite sprite(rows_of(kStartArt, 16), kDockInk, '\0', 0, 0, 1);
  return sprite;
}

const Sprite& Sprite::dock_terminal() {
  static const Sprite sprite(rows_of(kTerminalArt, 16), kDockInk, '\0', 0, 0, 1);
  return sprite;
}

const Sprite& Sprite::arrow() {
  static const Sprite sprite(rows_of(kArrowArt, 24), kPointerInk, '.', 0, 0, 2);
  return sprite;
}

const Sprite& Sprite::resize_arrows() {
  static const Sprite sprite(rows_of(kResizeArt, 19), kPointerInk, '.', 9, 9, 2);
  return sprite;
}

const Sprite& Sprite::hand() {
  static const Sprite sprite(rows_of(kHandArt, 20), kPointerInk, '.', 8, 0, 2);
  return sprite;
}

const Sprite& Sprite::beam() {
  static const Sprite sprite(rows_of(kBeamArt, 21), kPointerInk, '.', 7, 10, 2);
  return sprite;
}

}  // namespace davewm
