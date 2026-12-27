// SPDX-License-Identifier: Apache-2.0

#include "sprite.h"

#include "cursors.h"

#include <cstring>

namespace davewm {
namespace {

constexpr uint32_t kOpaqueAlpha = 0xff000000u;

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
    {'B', 0x003070c0},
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

// Generic window: blue title bar, a red close lamp, and a document.
constexpr const char* kWindowArt[] = {
    "WWWWWWWWWWWWWWWW", "WBBBBBBBBBBBBRRW", "WBBBBBBBBBBBBBBW",
    "WWWWWWWWWWWWWWWW", "W..............W", "W.WWWWWWWWWWWW.W",
    "W.W..........W.W", "W.W.WWWWWWWW.W.W", "W.W.W......W.W.W",
    "W.W.W......W.W.W", "W.W.WWWWWWWW.W.W", "W.W..........W.W",
    "W.WWWWWWWWWWWW.W", "W..............W", "W..............W",
    "WWWWWWWWWWWWWWWW",
};

static_assert(rows_sized(kStartArt, 16));
static_assert(rows_sized(kTerminalArt, 16));
static_assert(rows_sized(kWindowArt, 16));

std::span<const char* const> rows_of(const char* const* rows, size_t n) {
  return std::span<const char* const>(rows, n);
}

inline uint32_t blend_premul(uint32_t dst_xrgb, uint32_t src_argb) {
  const uint32_t a = src_argb >> 24;
  const uint32_t ia = 255u - a;
  const uint32_t sr = (src_argb >> 16) & 0xffu;
  const uint32_t sg = (src_argb >> 8) & 0xffu;
  const uint32_t sb = src_argb & 0xffu;
  const uint32_t dr = (dst_xrgb >> 16) & 0xffu;
  const uint32_t dg = (dst_xrgb >> 8) & 0xffu;
  const uint32_t db = dst_xrgb & 0xffu;
  uint32_t r = sr + (dr * ia + 127u) / 255u;
  uint32_t g = sg + (dg * ia + 127u) / 255u;
  uint32_t b = sb + (db * ia + 127u) / 255u;
  if (r > 255u) r = 255u;
  if (g > 255u) g = 255u;
  if (b > 255u) b = 255u;
  return (r << 16) | (g << 8) | b;
}

}  // namespace

Sprite::Sprite(std::span<const char* const> rows,
               std::span<const Swatch> swatches, char transparent, int hot_x,
               int hot_y, int scale)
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
      pixels_[static_cast<size_t>(y * width_ + x)] =
          kOpaqueAlpha | (color & 0x00ffffffu);
    }
  }
}

Sprite::Sprite(int width, int height, std::span<const uint32_t> argb_premul,
               int hot_x, int hot_y, int scale)
    : width_(width),
      height_(height),
      hot_x_(hot_x),
      hot_y_(hot_y),
      scale_(scale < 1 ? 1 : scale) {
  if (width_ < 1 || height_ < 1 ||
      argb_premul.size() < static_cast<size_t>(width_ * height_)) {
    width_ = 0;
    height_ = 0;
    return;
  }
  pixels_.assign(argb_premul.begin(),
                 argb_premul.begin() + static_cast<ptrdiff_t>(width_ * height_));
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
      const uint32_t alpha = sample >> 24;
      if (alpha == 0) {
        continue;
      }
      const uint32_t opaque_color = sample & 0x00ffffffu;
      for (int py = 0; py < scale; py++) {
        const int dy = y + sy * scale + py;
        if (dy < 0 || dy >= clip_h) {
          continue;
        }
        const size_t row_off = static_cast<size_t>(dy) * stride;
        for (int px = 0; px < scale; px++) {
          const int dx = x + sx * scale + px;
          if (dx < 0 || dx >= clip_w) {
            continue;
          }
          const size_t off = row_off + static_cast<size_t>(dx) * 4;
          if (off + 4 > pix.size()) {
            continue;
          }
          if (alpha == 255u) {
            std::memcpy(pix.data() + off, &opaque_color, 4);
          } else {
            uint32_t dst_px = 0;
            std::memcpy(&dst_px, pix.data() + off, 4);
            const uint32_t out_px = blend_premul(dst_px, sample);
            std::memcpy(pix.data() + off, &out_px, 4);
          }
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

const Sprite& Sprite::dock_window() {
  static const Sprite sprite(rows_of(kWindowArt, 16), kDockInk, '\0', 0, 0, 1);
  return sprite;
}

const Sprite& Sprite::arrow() {
  static const Sprite sprite(kArrowCursorW, kArrowCursorH, kArrowCursorPixels,
                             kArrowCursorHotX, kArrowCursorHotY, 1);
  return sprite;
}

const Sprite& Sprite::resize_arrows() {
  static const Sprite sprite(kResizeCursorW, kResizeCursorH,
                             kResizeCursorPixels, kResizeCursorHotX,
                             kResizeCursorHotY, 1);
  return sprite;
}

const Sprite& Sprite::hand() {
  static const Sprite sprite(kHandCursorW, kHandCursorH, kHandCursorPixels,
                             kHandCursorHotX, kHandCursorHotY, 1);
  return sprite;
}

const Sprite& Sprite::beam() {
  static const Sprite sprite(kBeamCursorW, kBeamCursorH, kBeamCursorPixels,
                             kBeamCursorHotX, kBeamCursorHotY, 1);
  return sprite;
}

}  // namespace davewm
