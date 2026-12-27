// SPDX-License-Identifier: Apache-2.0
// A sprite is either character art expanded to opaque pixels or a premultiplied
// ARGB8888 bitmap (0xAARRGGBB). Dock icons use the BBC Mode 1 palette; pointers
// use anti-aliased 1:1 bitmaps with soft drop shadows.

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
  Sprite(int width, int height, std::span<const uint32_t> argb_premul,
         int hot_x, int hot_y, int scale = 1);

  [[nodiscard]] int width() const { return width_; }
  [[nodiscard]] int height() const { return height_; }
  [[nodiscard]] int hot_x() const { return hot_x_; }
  [[nodiscard]] int hot_y() const { return hot_y_; }
  [[nodiscard]] int scale() const { return scale_; }
  [[nodiscard]] int pixel_width() const { return width_ * scale_; }
  [[nodiscard]] int pixel_height() const { return height_ * scale_; }

  // Draw at |x|,|y|. |scale| <= 0 uses the sprite's own scale. Transparent
  // pixels are skipped and partial alpha is blended over |pix|. Clips to
  // |clip_w| by |clip_h|.
  void blit(std::span<uint8_t> pix, uint32_t stride, int x, int y, int scale,
            int clip_w, int clip_h) const;

  [[nodiscard]] static const Sprite& dock_start();
  [[nodiscard]] static const Sprite& dock_terminal();
  [[nodiscard]] static const Sprite& dock_window();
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
  // Row-major premultiplied ARGB8888 (0xAARRGGBB). Alpha 0 is transparent.
  std::vector<uint32_t> pixels_;
};

}  // namespace davewm
