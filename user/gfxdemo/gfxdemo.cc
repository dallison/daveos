// SPDX-License-Identifier: Apache-2.0
// /bin/gfxdemo: MOS-style drawing in a davewm window.

#include "window.h"

#include <graphics>

int main() {
  graphics::Window window;
  if (!window.open("Graphics", 640, 480)) {
    return 1;
  }
  graphics::Canvas& canvas = window.canvas();
  canvas.clear(graphics::Color::rgb(16, 24, 40));
  canvas.set_color(graphics::kYellow);
  canvas.draw_text(24, 20, "DaveOS graphics", 2);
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
  canvas.draw_text(160, 400, "move_to / line_to / triangle; close to quit");
  if (!window.present()) {
    return 1;
  }
  for (;;) {
    davewm::Event ev;
    if (!window.next_event(&ev, true)) {
      break;
    }
    if (ev.kind == davewm::Event::Kind::Close) {
      break;
    }
  }
  window.close();
  return 0;
}
