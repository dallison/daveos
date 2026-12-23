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

/* Map a Unicode box-drawing code point to the VT100 ACS letter, or 0. */
inline uint8_t utf8_box_acs(uint32_t cp) {
  switch (cp) {
    case 0x2500:
    case 0x2501:
    case 0x2504:
    case 0x2505:
    case 0x2508:
    case 0x2509:
      return 'q';
    case 0x2502:
    case 0x2503:
    case 0x2506:
    case 0x2507:
    case 0x250a:
    case 0x250b:
      return 'x';
    case 0x250c:
    case 0x250d:
    case 0x250e:
    case 0x250f:
    case 0x256d:
      return 'l';
    case 0x2510:
    case 0x2511:
    case 0x2512:
    case 0x2513:
    case 0x256e:
      return 'k';
    case 0x2514:
    case 0x2515:
    case 0x2516:
    case 0x2517:
    case 0x2570:
      return 'm';
    case 0x2518:
    case 0x2519:
    case 0x251a:
    case 0x251b:
    case 0x256f:
      return 'j';
    case 0x251c:
    case 0x251d:
    case 0x251e:
    case 0x251f:
    case 0x2520:
    case 0x2521:
    case 0x2522:
    case 0x2523:
      return 't';
    case 0x2524:
    case 0x2525:
    case 0x2526:
    case 0x2527:
    case 0x2528:
    case 0x2529:
    case 0x252a:
    case 0x252b:
      return 'u';
    case 0x252c:
    case 0x252d:
    case 0x252e:
    case 0x252f:
    case 0x2530:
    case 0x2531:
    case 0x2532:
    case 0x2533:
      return 'w';
    case 0x2534:
    case 0x2535:
    case 0x2536:
    case 0x2537:
    case 0x2538:
    case 0x2539:
    case 0x253a:
    case 0x253b:
      return 'v';
    case 0x253c:
    case 0x253d:
    case 0x253e:
    case 0x253f:
    case 0x2540:
    case 0x2541:
    case 0x2542:
    case 0x2543:
    case 0x2544:
    case 0x2545:
    case 0x2546:
    case 0x2547:
    case 0x2548:
    case 0x2549:
    case 0x254a:
    case 0x254b:
      return 'n';
    default:
      return 0;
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
