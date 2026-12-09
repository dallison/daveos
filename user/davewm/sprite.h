// SPDX-License-Identifier: Apache-2.0
// A sprite is a grid of character art expanded to XRGB8888 pixels.
//
// Dock icons use the BBC Mode 1 palette: '.' black, 'G' green, 'R' red,
// 'W' white, and every pixel is drawn. Pointers use '#' and '@' with '.'
// left transparent. The hot spot and scale are part of the sprite.

#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace davewm {

struct Swatch {
  char ch = 0;
  uint32_t color = 0;
};

class Sprite {
 public:
  Sprite() = default;
  Sprite(std::span<const char* const> rows, std::span<const Swatch> swatches,
         char transparent, int hot_x, int hot_y, int scale);

  [[nodiscard]] int width() const { return width_; }
  [[nodiscard]] int height() const { return height_; }
  [[nodiscard]] int hot_x() const { return hot_x_; }
  [[nodiscard]] int hot_y() const { return hot_y_; }
  [[nodiscard]] int scale() const { return scale_; }
  [[nodiscard]] int pixel_width() const { return width_ * scale_; }
  [[nodiscard]] int pixel_height() const { return height_ * scale_; }

  // Draw at |x|,|y|. |scale| <= 0 uses the sprite's own scale. Transparent
  // pixels are skipped. Clips to |clip_w| by |clip_h|.
  void blit(std::span<uint8_t> pix, uint32_t stride, int x, int y, int scale,
            int clip_w, int clip_h) const;

  [[nodiscard]] static const Sprite& dock_start();
  [[nodiscard]] static const Sprite& dock_terminal();
  [[nodiscard]] static const Sprite& arrow();
  [[nodiscard]] static const Sprite& resize_arrows();
  [[nodiscard]] static const Sprite& hand();
  [[nodiscard]] static const Sprite& beam();

 private:
  int width_ = 0;
  int height_ = 0;
  int hot_x_ = 0;
  int hot_y_ = 0;
  int scale_ = 1;
  // Row-major. 0 is transparent. Any other value is 0x01000000 plus the
  // XRGB color, so a black pixel is not mistaken for a hole.
  std::vector<uint32_t> pixels_;
};

}  // namespace davewm
