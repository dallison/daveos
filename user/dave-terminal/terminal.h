// SPDX-License-Identifier: Apache-2.0
// Character grid, VT escape parser, and dirty-row drawing.

#pragma once

#include "font_ptmono.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <vector>

namespace dave_terminal {

constexpr int kScrollBarPx = 12;
constexpr int kMaxParams = 16;
constexpr uint8_t kDefaultFg = 7;
constexpr uint8_t kDefaultBg = 0;
constexpr uint8_t kAttrBold = 1;
constexpr uint8_t kAttrUnderline = 2;
constexpr uint8_t kAttrInverse = 4;

// The 16 colours of a VGA-style text screen, as 0x00RRGGBB.
inline constexpr uint32_t kPalette[16] = {
    0x000000, 0xcd0000, 0x00cd00, 0xcdcd00, 0x0000ee, 0xcd00cd, 0x00cdcd,
    0xe5e5e5, 0x7f7f7f, 0xff0000, 0x00ff00, 0xffff00, 0x5c5cff, 0xff00ff,
    0x00ffff, 0xffffff,
};

// xterm 256-colour cube and greyscale, as 0x00RRGGBB.
inline uint32_t xterm_rgb(uint8_t n) {
  if (n < 16) {
    return kPalette[n];
  }
  if (n < 232) {
    const int i = n - 16;
    const int r = i / 36;
    const int g = (i / 6) % 6;
    const int b = i % 6;
    const auto lev = [](int v) { return v == 0 ? 0 : 55 + v * 40; };
    return (static_cast<uint32_t>(lev(r)) << 16) |
           (static_cast<uint32_t>(lev(g)) << 8) |
           static_cast<uint32_t>(lev(b));
  }
  const int v = 8 + (n - 232) * 10;
  return (static_cast<uint32_t>(v) << 16) | (static_cast<uint32_t>(v) << 8) |
         static_cast<uint32_t>(v);
}

struct Cell {
  uint8_t ch = ' ';
  uint8_t fg = kDefaultFg;
  uint8_t bg = kDefaultBg;
  uint8_t acs = 0;
  uint8_t attr = 0;
};

// Bytes from one key event. |forward| is what the pty should see.
// Clipboard chords leave it empty and set |redraw| when the highlight changes.
// |font_delta| is +1 or -1 for an xterm font-size chord, which is not forwarded.
struct KeyResult {
  std::string forward;
  bool redraw = false;
  int font_delta = 0;
};

class Terminal {
 public:
  Terminal(int cols, int rows, int scale, uint32_t stride, bool swap_rb);

  [[nodiscard]] int cols() const { return cols_; }
  [[nodiscard]] int rows() const { return rows_; }
  [[nodiscard]] int scale() const { return scale_; }
  [[nodiscard]] int cell_w() const { return font_for_scale(scale_).width; }
  [[nodiscard]] int cell_h() const { return font_for_scale(scale_).height; }
  void set_scale(int scale);

  // Consumes bytes until |max_new_scrolls| rows have joined the scroll, or
  // the grid is marked for a full repaint. A negative limit consumes
  // everything. Returns how many bytes were taken.
  size_t feed(std::span<const uint8_t> bytes, int max_new_scrolls);
  [[nodiscard]] int pending_scroll() const { return pending_scroll_; }
  // Draws dirty rows into |pixels| (XRGB8888). Returns whether any row changed.
  [[nodiscard]] bool draw(std::span<uint8_t> pixels);

  // Regions of the window buffer written by the last draw() that returned
  // true. At most two: the dirty text rows, and the scrollbar when it moved.
  struct UpdateRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
  };
  [[nodiscard]] int take_updates(UpdateRect out[2]) const;
  void mark_all();
  // Rebuild the grid for a new size; copies the overlapping cells.
  void resize(int cols, int rows, uint32_t stride);
  [[nodiscard]] std::string take_reply();
  [[nodiscard]] const Cell& cell_at(int r, int c) const { return at(r, c); }
  [[nodiscard]] int cursor_row() const { return row_; }
  [[nodiscard]] int cursor_col() const { return col_; }
  [[nodiscard]] bool alt_screen() const { return alt_; }
  [[nodiscard]] bool cursor_visible() const { return cursor_visible_; }
  [[nodiscard]] int history_lines() const {
    return static_cast<int>(history_.size());
  }

  // |x| and |y| are pixels in the window buffer. Button 1 drags a selection
  // (or the scrollbar). A second click on the same cell selects a word, a
  // third selects the line, and a later single click clears that highlight.
  // Dragging above the first row or below the last scrolls the view and
  // extends the selection. Buttons 2 and 3 paste the selection into the pty.
  // Buttons 4 and 5 scroll. Returns whether the buffer should be drawn again.
  [[nodiscard]] bool on_pointer(int x, int y, int button, bool pressed);
  [[nodiscard]] bool on_motion(int x, int y);
  // One step of a selection drag held past the top or bottom row. Motion
  // calls this too; the window loop calls it on its poll so the view keeps
  // moving while the pointer stays still. Farther from the grid moves more
  // rows per step. Returns whether the grid changed.
  [[nodiscard]] bool scroll_selection();
  // How long the window should wait before the next selection step. Fifty
  // milliseconds at the edge, shorter as the pointer moves farther away.
  [[nodiscard]] int selection_wake_ms() const;
  // One byte of a key. Ctrl+Shift+C/V/X arrive as xterm modifyOtherKeys
  // (CSI 27 ; 6 ; code ~) and edit the clipboard. Shift+keypad plus and
  // minus, and Ctrl+Shift plus and minus, change the font size. Return
  // while scrolled into history jumps to the live end. Anything else,
  // including a lone Escape, is returned in KeyResult::forward once it is
  // complete.
  [[nodiscard]] KeyResult on_key(uint8_t b);
  // An incomplete escape held across a quiet poll. Empty when nothing is held.
  [[nodiscard]] std::string flush_key();
  // Text from the last paste (mouse or Ctrl+Shift+V). Empty when there is
  // nothing to write to the pty.
  [[nodiscard]] std::string take_paste();
  // Text just copied, for davewm to share with other windows. Empty when
  // this event did not copy anything.
  [[nodiscard]] std::string take_publish();
  // Clipboard pushed by davewm. Does not publish it again.
  void adopt_clipboard(std::string text);

 private:
  enum class State { Ground, Escape, Charset, CharsetG1, Csi, Osc, OscEsc };

  [[nodiscard]] uint32_t to_fb(uint32_t rgb) const;
  [[nodiscard]] Cell& at(int r, int c);
  [[nodiscard]] const Cell& at(int r, int c) const;
  void touch(int r);
  void step(uint8_t c);
  void ground(uint8_t c);
  void escape(uint8_t c);
  void csi_byte(uint8_t c);
  void push_param();
  [[nodiscard]] int param(int i, int def) const;
  void csi(uint8_t final);
  void csi_private(uint8_t final);
  void erase_span(int r, int from, int to);
  void erase_line(int mode);
  void erase_display(int mode);
  void sgr();
  void reset_attributes();
  // Full reset (ESC c): clear screen, home cursor, sane attrs, Ground state.
  void full_reset();
  void put(uint8_t c);
  void put_acs(uint8_t c);
  void utf8_byte(uint8_t c);
  void newline();
  void index();
  void reverse_index();
  void scroll();
  void scroll_up(int top, int bot, bool to_history);
  void scroll_down(int top, int bot);
  void insert_chars(int n);
  void delete_chars(int n);
  void insert_lines(int n);
  void delete_lines(int n);
  void erase_chars(int n);
  void set_mode(int mode, bool on);
  void enter_alt();
  void leave_alt();
  void save_cursor();
  void restore_cursor();
  void reset_tabs();
  [[nodiscard]] int next_tab(int col) const;
  [[nodiscard]] Cell blank_cell() const;
  void clamp_cursor();

  struct BarGeom {
    int x = 0;
    int height = 0;
    int thumb_y = 0;
    int thumb_h = 0;
    int travel = 0;
    int max_view = 0;
  };
  [[nodiscard]] BarGeom bar_geom() const;
  [[nodiscard]] Cell cell_at_view(int r, int c) const;
  [[nodiscard]] Cell cell_abs(int abs_row, int col) const;
  [[nodiscard]] bool cell_from_px(int x, int y, int* abs_row, int* col) const;
  [[nodiscard]] bool in_selection(int abs_row, int col) const;
  [[nodiscard]] std::string selection_text() const;
  void clear_selection();
  void store_copy(const std::string& text);
  void span_at(int row, int col, int* c0, int* c1) const;
  [[nodiscard]] bool set_sel(int r0, int c0, int r1, int c1);
  [[nodiscard]] bool select_words(int ar, int ac, int br, int bc);
  [[nodiscard]] bool select_lines(int ar, int br);
  [[nodiscard]] bool extend_selection(int abs_row, int col);
  // Rows past the nearest grid edge. One when the pointer has only just
  // left the text.
  [[nodiscard]] int rows_outside() const;
  // Positive |delta| moves the view toward older lines.
  [[nodiscard]] bool scroll_view(int delta);
  void paint_bar(std::span<uint8_t> pixels) const;

  int cols_;
  int rows_;
  int scale_;
  uint32_t stride_;
  std::vector<Cell> cells_;
  std::deque<std::vector<Cell>> history_;
  std::vector<bool> dirty_;
  int view_ = 0;
  // Lines scrolled since the last draw while following the live end.
  // Negative means the pixels are stale and the next draw repaints all rows.
  int pending_scroll_ = 0;
  int last_cursor_vp_ = -1;
  int update_n_ = 0;
  UpdateRect updates_[2]{};
  enum class SelKind { Char, Word, Line };
  enum class SelEdge { Inside, Above, Below };
  enum class KeyHold { None, Esc, Csi };

  bool dragging_ = false;
  bool selecting_ = false;
  bool has_sel_ = false;
  SelKind sel_kind_ = SelKind::Char;
  int sel_a_row_ = 0;
  int sel_a_col_ = 0;
  int sel_b_row_ = 0;
  int sel_b_col_ = 0;
  int anchor_row_ = 0;
  int anchor_col_ = 0;
  SelEdge sel_edge_ = SelEdge::Inside;
  int sel_px_ = 0;
  int sel_py_ = 0;
  uint64_t sel_scroll_ms_ = 0;
  int click_count_ = 0;
  int click_row_ = -1;
  int click_col_ = -1;
  uint64_t click_ms_ = 0;
  std::string clipboard_;
  std::string publish_;
  std::string paste_;
  KeyHold key_hold_ = KeyHold::None;
  std::string key_buf_;
  bool bar_dirty_ = true;
  size_t last_bar_hist_ = 0;
  int last_bar_view_ = -1;
  int last_bar_rows_ = -1;
  int drag_y_ = 0;
  int drag_view_ = 0;
  Cell blank_{};
  bool swap_rb_;
  uint32_t palette_[16] = {};
  std::string reply_;

  int row_ = 0;
  int col_ = 0;
  int saved_row_ = 0;
  int saved_col_ = 0;
  uint8_t fg_ = kDefaultFg;
  uint8_t bg_ = kDefaultBg;
  uint8_t attr_ = 0;
  bool inverse_ = false;
  bool acs_ = false;
  bool g0_acs_ = false;
  // VT100/xterm default G1 to DEC graphics so SO/SI (Curio smacs/rmacs) work
  // without ESC ) 0.
  bool g1_acs_ = true;
  bool shift_out_ = false;
  bool alt_ = false;
  bool wrap_ = true;
  bool origin_ = false;
  bool app_cursor_ = false;
  bool cursor_visible_ = true;
  bool bracket_paste_ = false;
  int scroll_top_ = 0;
  int scroll_bot_ = 0;
  std::vector<uint8_t> tabs_;
  std::vector<Cell> main_cells_;
  int main_row_ = 0;
  int main_col_ = 0;
  uint8_t saved_fg_ = kDefaultFg;
  uint8_t saved_bg_ = kDefaultBg;
  uint8_t saved_attr_ = 0;
  bool saved_acs_ = false;
  bool saved_g0_acs_ = false;
  bool saved_g1_acs_ = true;
  bool saved_shift_out_ = false;

  State state_ = State::Ground;
  int params_[kMaxParams] = {};
  int nparams_ = 0;
  int param_ = -1;
  bool private_ = false;
  uint32_t utf8_cp_ = 0;
  int utf8_left_ = 0;
};

}  // namespace dave_terminal
