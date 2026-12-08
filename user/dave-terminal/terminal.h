// SPDX-License-Identifier: Apache-2.0
// Character grid, VT escape parser, and dirty-row drawing.

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace dave_terminal {

constexpr int kCell = 8;
constexpr int kScrollBarPx = 12;
constexpr int kMaxParams = 8;
constexpr uint8_t kDefaultFg = 7;
constexpr uint8_t kDefaultBg = 0;

// The 16 colours of a VGA-style text screen, as 0x00RRGGBB.
inline constexpr uint32_t kPalette[16] = {
    0x000000, 0xcd0000, 0x00cd00, 0xcdcd00, 0x0000ee, 0xcd00cd, 0x00cdcd,
    0xe5e5e5, 0x7f7f7f, 0xff0000, 0x00ff00, 0xffff00, 0x5c5cff, 0xff00ff,
    0x00ffff, 0xffffff,
};

struct Cell {
  uint8_t ch = ' ';
  uint8_t fg = kDefaultFg;
  uint8_t bg = kDefaultBg;
};

class Terminal {
 public:
  Terminal(int cols, int rows, int scale, uint32_t stride, bool swap_rb);

  [[nodiscard]] int cols() const { return cols_; }
  [[nodiscard]] int rows() const { return rows_; }

  void feed(std::span<const uint8_t> bytes);
  // Draws dirty rows into |pixels| (XRGB8888). Returns whether any row changed.
  [[nodiscard]] bool draw(std::span<uint8_t> pixels);
  void mark_all();
  // Rebuild the grid for a new size; copies the overlapping cells.
  void resize(int cols, int rows, uint32_t stride);
  [[nodiscard]] std::string take_reply();

  // |x| and |y| are pixels in the window buffer. Button 1 is the left
  // button. Button 4 scrolls toward older lines, button 5 toward the live
  // end. Returns whether the buffer should be drawn again.
  [[nodiscard]] bool on_pointer(int x, int y, int button, bool pressed);
  [[nodiscard]] bool on_motion(int y);

 private:
  enum class State { Ground, Escape, Csi, Osc, OscEsc };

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
  void erase_span(int r, int from, int to);
  void erase_line(int mode);
  void erase_display(int mode);
  void sgr();
  void reset_attributes();
  // Full reset (ESC c): clear screen, home cursor, sane attrs, Ground state.
  void full_reset();
  void put(uint8_t c);
  void newline();
  void scroll();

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
  // Positive |delta| moves the view toward older lines.
  [[nodiscard]] bool scroll_view(int delta);
  void paint_bar(std::span<uint8_t> pixels) const;

  int cols_;
  int rows_;
  int scale_;
  uint32_t stride_;
  std::vector<Cell> cells_;
  std::vector<std::vector<Cell>> history_;
  std::vector<bool> dirty_;
  int view_ = 0;
  bool dragging_ = false;
  bool bar_dirty_ = false;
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
  bool inverse_ = false;

  State state_ = State::Ground;
  int params_[kMaxParams] = {};
  int nparams_ = 0;
  int param_ = -1;
  bool private_ = false;
};

}  // namespace dave_terminal
