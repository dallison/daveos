// SPDX-License-Identifier: Apache-2.0
// Feed VT100 / xterm sequences into dave-terminal's parser and check the grid.

#include "terminal.h"

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

int g_fails = 0;

void feed(dave_terminal::Terminal& t, std::string_view s) {
  t.feed(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()),
                                 s.size()),
         -1);
}

void expect(bool ok, const char* what) {
  if (!ok) {
    std::printf("vt_check FAIL %s\n", what);
    g_fails++;
  }
}

void expect_str(const std::string& got, const char* want, const char* what) {
  if (got != want) {
    std::printf("vt_check FAIL %s (got '%s' want '%s')\n", what, got.c_str(),
                want);
    g_fails++;
  }
}

void live_end(dave_terminal::Terminal& t) {
  (void)t.on_pointer(1, 1, 5, true);
  (void)t.on_pointer(1, 1, 5, true);
}

}  // namespace

int main() {
  constexpr int kCols = 20;
  constexpr int kRows = 8;
  const int cw = dave_terminal::font_for_scale(1).width;
  const uint32_t stride =
      static_cast<uint32_t>((kCols * cw + dave_terminal::kScrollBarPx) * 4);
  dave_terminal::Terminal t(kCols, kRows, 1, stride, false);

  feed(t, "ABC");
  expect(t.cell_at(0, 0).ch == 'A' && t.cell_at(0, 1).ch == 'B' &&
             t.cell_at(0, 2).ch == 'C',
         "plain text");
  expect(t.cursor_row() == 0 && t.cursor_col() == 3, "cursor after text");

  feed(t, "\x1b[2;3HX");
  expect(t.cell_at(1, 2).ch == 'X', "CUP");

  feed(t, "\x1b[1;31mR\x1b[0m");
  expect(t.cell_at(1, 3).ch == 'R' && t.cell_at(1, 3).fg == 1, "SGR 16-color");

  feed(t, "\x1b[38;5;196mZ\x1b[0m");
  expect(t.cell_at(1, 4).ch == 'Z' && t.cell_at(1, 4).fg == 196, "SGR 256");

  feed(t, "\x1b[1;4mU\x1b[0m");
  expect((t.cell_at(1, 5).attr & dave_terminal::kAttrBold) != 0 &&
             (t.cell_at(1, 5).attr & dave_terminal::kAttrUnderline) != 0,
         "bold underline");

  feed(t, "\x1b[7mI\x1b[27m");
  expect((t.cell_at(1, 6).attr & dave_terminal::kAttrInverse) != 0, "inverse");

  feed(t, "\x1b[2J\x1b[HMAIN");
  feed(t, "\x1b[?1049h");
  expect(t.alt_screen(), "enter alt");
  expect(t.cell_at(0, 0).ch == ' ', "alt cleared");
  feed(t, "ALT");
  expect(t.cell_at(0, 0).ch == 'A', "alt write");
  feed(t, "\x1b[?1049l");
  expect(!t.alt_screen(), "leave alt");
  expect(t.cell_at(0, 0).ch == 'M' && t.cell_at(0, 1).ch == 'A', "main restored");

  feed(t, "\x1b[3;5H\x1b[6n");
  expect(t.take_reply() == "\x1b[3;5R", "DSR");

  feed(t, "\x1b[c");
  expect(t.take_reply() == "\x1b[?1;2c", "DA");

  feed(t, "\x1b[2J\x1b[H");
  for (int r = 0; r < kRows; r++) {
    char line[8];
    std::snprintf(line, sizeof(line), "\x1b[%d;1H%c", r + 1, 'A' + r);
    feed(t, line);
  }
  feed(t, "\x1b[2;4r\x1b[4;1H\n");
  expect(t.cell_at(1, 0).ch == 'C' && t.cell_at(2, 0).ch == 'D' &&
             t.cell_at(3, 0).ch == ' ',
         "DECSTBM scroll");
  expect(t.cell_at(0, 0).ch == 'A' && t.cell_at(4, 0).ch == 'E',
         "DECSTBM outside");

  feed(t, "\x1b[r\x1b[2J\x1b[Habcdef");
  feed(t, "\x1b[1;3H\x1b[2@");
  expect(t.cell_at(0, 2).ch == ' ' && t.cell_at(0, 4).ch == 'c', "ICH");
  feed(t, "\x1b[2P");
  expect(t.cell_at(0, 2).ch == 'c', "DCH");

  feed(t, "\x1b[?25l");
  expect(!t.cursor_visible(), "hide cursor");
  feed(t, "\x1b[?25h");
  expect(t.cursor_visible(), "show cursor");

  feed(t, "\x1b[2J\x1b[H\x1b(0qq\x1b(B");
  expect(t.cell_at(0, 0).acs == 1 && t.cell_at(0, 0).ch == 'q', "ACS G0");

  feed(t, "\x1b[2J\x1b[H\x0f\x0eqq\x0fq");
  expect(t.cell_at(0, 0).acs == 1 && t.cell_at(0, 1).acs == 1 &&
             t.cell_at(0, 2).acs == 0 && t.cell_at(0, 2).ch == 'q',
         "ACS SO/SI");

  feed(t, "\x1b[2J\x1b[H\xe2\x94\x80\xe2\x94\x82\xe2\x94\x8c\xe2\x94\x90");
  expect(t.cell_at(0, 0).acs == 1 && t.cell_at(0, 0).ch == 'q' &&
             t.cell_at(0, 1).acs == 1 && t.cell_at(0, 1).ch == 'x' &&
             t.cell_at(0, 2).acs == 1 && t.cell_at(0, 2).ch == 'l' &&
             t.cell_at(0, 3).acs == 1 && t.cell_at(0, 3).ch == 'k',
         "UTF-8 box");

  feed(t, "\x1b[2J\x1b[H\x1b[?7l");
  for (int i = 0; i < kCols + 3; i++) {
    feed(t, "W");
  }
  expect(t.cursor_col() == kCols - 1 && t.cell_at(0, kCols - 1).ch == 'W' &&
             t.cell_at(1, 0).ch == ' ',
         "no wrap");
  feed(t, "\x1b[?7h");

  feed(t, "\x1b[2J\x1b[H\tX");
  expect(t.cell_at(0, 8).ch == 'X', "tab");

  feed(t, "\x1b[2J\x1b[H");
  for (int r = 0; r < kRows + 3; r++) {
    char line[16];
    std::snprintf(line, sizeof(line), "L%d\r\n", r);
    feed(t, line);
  }
  expect(t.history_lines() >= 3, "scrollback grew");
  feed(t, "\x1b[3J");
  expect(t.history_lines() == 0, "ED 3 clears scrollback");

  feed(t, "\x1b[2J\x1b[H");
  for (int i = 0; i < kRows + 3; i++) {
    char line[8];
    std::snprintf(line, sizeof(line), "%c\r\n", 'A' + i);
    feed(t, line);
  }
  expect(t.history_lines() == 4, "select scrollback size");
  expect(t.cell_at(0, 0).ch == 'E' && t.cell_at(6, 0).ch == 'K',
         "select live grid");

  const int ch = t.cell_h();
  const int grid_h = kRows * ch;
  // A throwaway click keeps the next press from counting as a double-click.
  auto arm = [&](int x, int y) {
    (void)t.on_pointer(1, ch * 4 + 1, 1, true);
    (void)t.on_pointer(1, ch * 4 + 1, 1, false);
    (void)t.take_publish();
    (void)t.on_pointer(x, y, 1, true);
  };

  live_end(t);
  arm(1, ch + 1);
  (void)t.on_motion(1, ch * 2 + 1);
  (void)t.on_pointer(1, ch * 2 + 1, 1, false);
  expect_str(t.take_publish(), "F\nG", "drag inside the grid");

  live_end(t);
  arm(1, 1);
  (void)t.on_motion(1, -1);
  (void)t.scroll_selection();
  (void)t.on_pointer(1, -1, 1, false);
  expect_str(t.take_publish(), "D\nE", "drag above scrolls one line");

  live_end(t);
  arm(1, 1);
  (void)t.on_motion(1, -ch);
  (void)t.on_pointer(1, -ch, 1, false);
  expect_str(t.take_publish(), "A\nB\nC\nD\nE",
             "drag further above scrolls faster");

  live_end(t);
  arm(1, 1);
  (void)t.on_motion(1, -1);
  (void)usleep(80000);
  (void)t.scroll_selection();
  (void)t.on_pointer(1, -1, 1, false);
  expect_str(t.take_publish(), "C\nD\nE", "held above keeps scrolling");

  live_end(t);
  (void)t.on_pointer(1, 1, 4, true);
  arm(1, (kRows - 1) * ch + 1);
  (void)t.on_motion(1, grid_h);
  (void)t.on_pointer(1, grid_h, 1, false);
  expect_str(t.take_publish(), "I\nJ", "drag below scrolls toward the live end");

  feed(t, "\x1b[2J\x1b[H\x1b[3J");
  constexpr int kLines = kRows + 40;
  for (int i = 0; i < kLines; i++) {
    char line[16];
    std::snprintf(line, sizeof(line), "%02d\r\n", i);
    feed(t, line);
  }
  expect(t.history_lines() == kLines - kRows + 1, "long scrollback");
  expect(t.cell_at(0, 0).ch == '4' && t.cell_at(0, 1).ch == '1',
         "long scrollback top");
  live_end(t);
  arm(1, 1);
  (void)t.on_motion(1, -ch);
  (void)t.on_pointer(1, -ch, 1, false);
  expect(t.take_publish().rfind("37\n", 0) == 0, "one cell above");
  live_end(t);
  arm(1, 1);
  (void)t.on_motion(1, -4 * ch);
  (void)t.on_pointer(1, -4 * ch, 1, false);
  expect(t.take_publish().rfind("16\n", 0) == 0, "four cells above is faster");

  if (g_fails != 0) {
    std::printf("vt_check %d failed\n", g_fails);
    return 1;
  }
  std::printf("vt_check ok\n");
  return 0;
}
