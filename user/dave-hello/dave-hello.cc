// SPDX-License-Identifier: Apache-2.0
// /bin/dave-hello: sample davewm client — a colored window with text.
#include "davewm_client.h"
#include "font8x8_basic.h"

#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace {

void put_glyph(uint8_t* pixels, uint32_t stride, int x, int y, char ch,
               uint32_t fg, uint32_t bg, int scale) {
  if (ch < 0 || ch >= 128) {
    ch = '?';
  }
  for (int py = 0; py < 8; py++) {
    uint8_t row = font8x8_basic[static_cast<unsigned char>(ch)][py];
    for (int px = 0; px < 8; px++) {
      uint32_t color = ((row >> px) & 1) ? fg : bg;
      for (int sy = 0; sy < scale; sy++) {
        for (int sx = 0; sx < scale; sx++) {
          int xx = x + px * scale + sx;
          int yy = y + py * scale + sy;
          std::memcpy(pixels + static_cast<size_t>(yy) * stride +
                          static_cast<size_t>(xx) * 4,
                      &color, 4);
        }
      }
    }
  }
}

void draw_text(uint8_t* pixels, uint32_t stride, int x, int y, const char* s,
               uint32_t fg, uint32_t bg, int scale) {
  for (int i = 0; s[i] != '\0'; i++) {
    put_glyph(pixels, stride, x + i * 8 * scale, y, s[i], fg, bg, scale);
  }
}

}  // namespace

int main() {
  davewm::Client wm;
  if (!wm.connect("dave-hello")) {
    static const char msg[] = "dave-hello: cannot connect to davewm\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    return 1;
  }
  constexpr uint32_t kW = 480;
  constexpr uint32_t kH = 240;
  constexpr uint32_t kStride = kW * 4;
  uint32_t id = wm.create_window("Hello", kW, kH);
  if (id == 0) {
    return 1;
  }
  // Teal plate with a white H so the dock task is distinct from a generic
  // window.
  uint32_t icon[16 * 16];
  for (int y = 0; y < 16; y++) {
    for (int x = 0; x < 16; x++) {
      uint32_t c = 0x00204060;
      if (x == 0 || y == 0 || x == 15 || y == 15) {
        c = 0x00e5e5e5;
      } else if ((x == 4 || x == 11) && y >= 3 && y <= 12) {
        c = 0x00e5e5e5;
      } else if (y == 7 && x >= 4 && x <= 11) {
        c = 0x00e5e5e5;
      }
      icon[y * 16 + x] = c;
    }
  }
  (void)wm.set_icon(id, icon, 16, 16);
  char name[64];
  std::snprintf(name, sizeof(name), "/davewm-hello-%u", id);
  int fd = -1;
  uint8_t* pix = nullptr;
  if (!davewm::make_shm_buffer(name, static_cast<size_t>(kStride) * kH, &fd,
                               &pix) ||
      !wm.set_buffer(id, name, kW, kH, kStride)) {
    return 1;
  }
  // Fill teal background and draw a greeting.
  for (uint32_t y = 0; y < kH; y++) {
    for (uint32_t x = 0; x < kW; x++) {
      uint32_t c = 0x00204060;
      std::memcpy(pix + static_cast<size_t>(y) * kStride +
                      static_cast<size_t>(x) * 4,
                  &c, 4);
    }
  }
  draw_text(pix, kStride, 24, 80, "Hello from DaveWM", 0x00e5e5e5, 0x00204060,
            2);
  draw_text(pix, kStride, 24, 120, "Close this window to exit", 0x00a0c0e0,
            0x00204060, 1);
  (void)wm.damage_all(id);

  for (;;) {
    davewm::Event ev;
    if (!wm.next_event(&ev, true)) {
      break;
    }
    if (ev.kind == davewm::Event::Kind::Close) {
      break;
    }
  }
  (void)wm.destroy_window(id);
  return 0;
}
