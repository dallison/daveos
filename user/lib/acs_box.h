/* VT100 alternate-charset box drawing: lines, corners, tees, and crosses.
 * Shared by dave-terminal and fbterm. */
#pragma once

#include <cstdint>

inline bool acs_is_box(uint8_t c) {
  switch (c) {
    case 'j':
    case 'k':
    case 'l':
    case 'm':
    case 'n':
    case 'q':
    case 't':
    case 'u':
    case 'v':
    case 'w':
    case 'x':
      return true;
    default:
      return false;
  }
}

inline uint8_t acs_ascii(uint8_t c) {
  switch (c) {
    case 'q':
    case 'o':
    case 's':
      return '-';
    case 'x':
      return '|';
    case 'a':
    case 'h':
    case '0':
      return '#';
    case '~':
      return 'o';
    case ',':
      return '<';
    case '+':
      return '>';
    case '.':
      return 'v';
    case '-':
      return '^';
    default:
      return '+';
  }
}

/* Pixel coverage 0 or 255 for ACS letter |c| in a |w| by |h| cell. */
inline uint8_t acs_pixel(uint8_t c, int w, int h, int x, int y) {
  if (w <= 0 || h <= 0 || x < 0 || y < 0 || x >= w || y >= h) {
    return 0;
  }
  bool left = false;
  bool right = false;
  bool up = false;
  bool down = false;
  switch (c) {
    case 'q':
      left = right = true;
      break;
    case 'x':
      up = down = true;
      break;
    case 'l':
      right = down = true;
      break;
    case 'k':
      left = down = true;
      break;
    case 'm':
      right = up = true;
      break;
    case 'j':
      left = up = true;
      break;
    case 't':
      up = down = right = true;
      break;
    case 'u':
      up = down = left = true;
      break;
    case 'w':
      left = right = down = true;
      break;
    case 'v':
      left = right = up = true;
      break;
    case 'n':
      left = right = up = down = true;
      break;
    default:
      return 0;
  }
  const int mx = w / 2;
  const int my = h / 2;
  const int tw = w >= 12 ? 2 : 1;
  const int th = h >= 16 ? 2 : 1;
  const int x0 = mx - tw / 2;
  const int x1 = x0 + tw - 1;
  const int y0 = my - th / 2;
  const int y1 = y0 + th - 1;
  const bool on_h = y >= y0 && y <= y1;
  const bool on_v = x >= x0 && x <= x1;
  if (on_h && ((left && x <= x1) || (right && x >= x0))) {
    return 255;
  }
  if (on_v && ((up && y <= y1) || (down && y >= y0))) {
    return 255;
  }
  return 0;
}
