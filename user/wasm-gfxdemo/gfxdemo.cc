// SPDX-License-Identifier: Apache-2.0
// wasm32 graphics demo: draw with libc Canvas, present through the renderer.

#include <graphics>

extern "C" void __daveos_present(const unsigned* pixels, int width, int height);
extern "C" int __daveos_closed(void);

int main() {
  graphics::Canvas canvas(640, 480);
  if (!canvas.ok()) {
    return 1;
  }
  canvas.clear(graphics::Color::rgb(16, 24, 40));
  canvas.set_color(graphics::kYellow);
  canvas.draw_text(24, 20, "wasm32 graphics", 2);
  canvas.set_color(graphics::kCyan);
  canvas.move_to(40, 80);
  canvas.line_to(600, 80);
  canvas.line_to(600, 420);
  canvas.line_to(40, 420);
  canvas.line_to(40, 80);
  canvas.set_color(graphics::kRed);
  canvas.fill_triangle(120, 360, 320, 120, 520, 360);
  canvas.set_color(graphics::kWhite);
  canvas.draw_triangle(120, 360, 320, 120, 520, 360);
  canvas.set_color(graphics::kGreen);
  canvas.fill_rect(48, 88, 80, 40);
  canvas.set_color(graphics::kWhite);
  canvas.draw_text(160, 400, "Canvas from wasm32; close to quit");
  canvas.swap_buffers();
  __daveos_present(canvas.front_pixels(), canvas.width(), canvas.height());
  while (__daveos_closed() == 0) {
  }
  return 0;
}
