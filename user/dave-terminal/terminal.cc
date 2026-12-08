// SPDX-License-Identifier: Apache-2.0

#include "terminal.h"

#include "font8x8_basic.h"

#include <algorithm>
#include <cstring>

namespace dave_terminal {
namespace {

constexpr int kScrollback = 500;

}  // namespace

Terminal::Terminal(int cols, int rows, int scale, uint32_t stride, bool swap_rb)
    : cols_(cols),
      rows_(rows),
      scale_(scale),
      stride_(stride),
      cells_(static_cast<size_t>(cols) * static_cast<size_t>(rows)),
      dirty_(static_cast<size_t>(rows), true),
      swap_rb_(swap_rb) {
  for (int i = 0; i < 16; i++) {
    palette_[i] = to_fb(kPalette[i]);
  }
}

void Terminal::feed(std::span<const uint8_t> bytes) {
  int before = row_;
  for (uint8_t b : bytes) {
    step(b);
  }
  touch(before);
  touch(row_);
}

bool Terminal::draw(std::span<uint8_t> pixels) {
  bool damaged = false;
  const int cell_px = kCell * scale_;
  for (int r = 0; r < rows_; r++) {
    if (!dirty_[static_cast<size_t>(r)]) {
      continue;
    }
    damaged = true;
    int cursor_col = std::min(col_, cols_ - 1);
    const int cursor_vp = row_ + view_;
    const size_t text_bytes =
        static_cast<size_t>(cols_) * static_cast<size_t>(cell_px) * 4;
    for (int py = 0; py < kCell; py++) {
      uint8_t* dst = pixels.data() +
                     static_cast<size_t>(r * cell_px + py * scale_) * stride_;
      for (int c = 0; c < cols_; c++) {
        const Cell cell = cell_at_view(r, c);
        bool cursor = r == cursor_vp && c == cursor_col;
        uint32_t fg = palette_[cell.fg & 15];
        uint32_t bg = palette_[cell.bg & 15];
        if (cursor) {
          uint32_t t = fg;
          fg = bg;
          bg = t;
        }
        uint8_t glyph =
            cell.ch < 128 ? static_cast<uint8_t>(font8x8_basic[cell.ch][py])
                          : 0;
        for (int px = 0; px < kCell; px++) {
          uint32_t pix = (glyph >> px) & 1 ? fg : bg;
          size_t x0 = static_cast<size_t>(c * cell_px + px * scale_);
          for (int sx = 0; sx < scale_; sx++) {
            std::memcpy(dst + (x0 + static_cast<size_t>(sx)) * 4, &pix, 4);
          }
        }
      }
      for (int sy = 1; sy < scale_; sy++) {
        std::memcpy(dst + static_cast<size_t>(sy) * stride_, dst, text_bytes);
      }
    }
    dirty_[static_cast<size_t>(r)] = false;
  }
  if (damaged || bar_dirty_) {
    paint_bar(pixels);
    bar_dirty_ = false;
    damaged = true;
  }
  return damaged;
}

void Terminal::mark_all() {
  for (size_t r = 0; r < dirty_.size(); r++) {
    dirty_[r] = true;
  }
}

void Terminal::resize(int cols, int rows, uint32_t stride) {
  if (cols < 1) {
    cols = 1;
  }
  if (rows < 1) {
    rows = 1;
  }
  std::vector<Cell> next(static_cast<size_t>(cols) * static_cast<size_t>(rows));
  const int copy_rows = std::min(rows_, rows);
  const int copy_cols = std::min(cols_, cols);
  for (int r = 0; r < copy_rows; r++) {
    for (int c = 0; c < copy_cols; c++) {
      next[static_cast<size_t>(r) * static_cast<size_t>(cols) +
           static_cast<size_t>(c)] = at(r, c);
    }
  }
  cells_ = std::move(next);
  dirty_.assign(static_cast<size_t>(rows), true);
  cols_ = cols;
  rows_ = rows;
  stride_ = stride;
  row_ = std::min(row_, rows_ - 1);
  col_ = std::min(col_, cols_ - 1);
  saved_row_ = std::min(saved_row_, rows_ - 1);
  saved_col_ = std::min(saved_col_, cols_ - 1);
  for (std::vector<Cell>& line : history_) {
    line.resize(static_cast<size_t>(cols_));
  }
  if (view_ > static_cast<int>(history_.size())) {
    view_ = static_cast<int>(history_.size());
  }
  dragging_ = false;
}

std::string Terminal::take_reply() {
  std::string out;
  out.swap(reply_);
  return out;
}

uint32_t Terminal::to_fb(uint32_t rgb) const {
  if (!swap_rb_) {
    return rgb;
  }
  uint32_t r = (rgb >> 16) & 0xff;
  uint32_t b = rgb & 0xff;
  return (b << 16) | (rgb & 0x00ff00) | r;
}

Cell& Terminal::at(int r, int c) {
  return cells_[static_cast<size_t>(r) * static_cast<size_t>(cols_) +
                static_cast<size_t>(c)];
}

const Cell& Terminal::at(int r, int c) const {
  return cells_[static_cast<size_t>(r) * static_cast<size_t>(cols_) +
                static_cast<size_t>(c)];
}

void Terminal::touch(int r) {
  const int vp = r + view_;
  if (vp < 0 || vp >= rows_) {
    return;
  }
  dirty_[static_cast<size_t>(vp)] = true;
}

void Terminal::step(uint8_t c) {
  switch (state_) {
    case State::Ground:
      ground(c);
      return;
    case State::Escape:
      escape(c);
      return;
    case State::Csi:
      csi_byte(c);
      return;
    case State::Osc:
      if (c == 0x07) {
        state_ = State::Ground;
      } else if (c == 0x1b) {
        state_ = State::OscEsc;
      }
      return;
    case State::OscEsc:
      state_ = State::Ground;
      return;
  }
}

void Terminal::ground(uint8_t c) {
  switch (c) {
    case 0x1b:
      state_ = State::Escape;
      return;
    case '\r':
      col_ = 0;
      return;
    case '\n':
      newline();
      return;
    case '\b':
      if (col_ > 0) {
        col_--;
      }
      return;
    case '\t': {
      int next = (col_ / 8 + 1) * 8;
      while (col_ < next && col_ < cols_) {
        put(' ');
      }
      return;
    }
    default:
      break;
  }
  if (c >= 0x20 && c < 0x7f) {
    put(c);
  }
}

void Terminal::escape(uint8_t c) {
  state_ = State::Ground;
  if (c == '[') {
    state_ = State::Csi;
    nparams_ = 0;
    param_ = -1;
    private_ = false;
    return;
  }
  if (c == ']') {
    state_ = State::Osc;
    return;
  }
  if (c == 'c') {
    // RIS — full reset (what /bin/reset sends).
    full_reset();
    return;
  }
  if (c == '7') {
    saved_row_ = row_;
    saved_col_ = col_;
  } else if (c == '8') {
    row_ = saved_row_;
    col_ = saved_col_;
  }
}

void Terminal::csi_byte(uint8_t c) {
  if (c >= '0' && c <= '9') {
    param_ = (param_ < 0 ? 0 : param_) * 10 + (c - '0');
    if (param_ > 100000) {
      param_ = 100000;
    }
    return;
  }
  if (c == ';') {
    push_param();
    return;
  }
  if (c == '?' || c == '>' || c == '!') {
    private_ = true;
    return;
  }
  if (c >= 0x40 && c <= 0x7e) {
    if (param_ >= 0 || nparams_ > 0) {
      push_param();
    }
    state_ = State::Ground;
    if (!private_) {
      csi(c);
    }
    return;
  }
}

void Terminal::push_param() {
  if (nparams_ < kMaxParams) {
    params_[nparams_++] = param_;
  }
  param_ = -1;
}

int Terminal::param(int i, int def) const {
  if (i >= nparams_ || params_[i] <= 0) {
    return def;
  }
  return params_[i];
}

void Terminal::csi(uint8_t final) {
  switch (final) {
    case 'A':
      row_ = std::max(0, row_ - param(0, 1));
      return;
    case 'B':
      row_ = std::min(rows_ - 1, row_ + param(0, 1));
      return;
    case 'C':
      col_ = std::min(cols_ - 1, col_ + param(0, 1));
      return;
    case 'D':
      col_ = std::max(0, col_ - param(0, 1));
      return;
    case 'G':
      col_ = std::clamp(param(0, 1) - 1, 0, cols_ - 1);
      return;
    case 'H':
    case 'f':
      row_ = std::clamp(param(0, 1) - 1, 0, rows_ - 1);
      col_ = std::clamp(param(1, 1) - 1, 0, cols_ - 1);
      return;
    case 'J':
      erase_display(param(0, 0));
      return;
    case 'K':
      erase_line(param(0, 0));
      return;
    case 'm':
      sgr();
      return;
    case 's':
      saved_row_ = row_;
      saved_col_ = col_;
      return;
    case 'u':
      row_ = saved_row_;
      col_ = saved_col_;
      return;
    case 'n':
      if (param(0, 0) == 6) {
        reply_ += "\x1b[" + std::to_string(row_ + 1) + ";" +
                  std::to_string(col_ + 1) + "R";
      }
      return;
    case 't':
      if (param(0, 0) == 18) {
        reply_ += "\x1b[8;" + std::to_string(rows_) + ";" +
                  std::to_string(cols_) + "t";
      }
      return;
    default:
      return;
  }
}

void Terminal::erase_span(int r, int from, int to) {
  for (int c = std::max(0, from); c < std::min(cols_, to); c++) {
    at(r, c) = Cell{' ', kDefaultFg, bg_};
  }
  touch(r);
}

void Terminal::erase_line(int mode) {
  if (mode == 0) {
    erase_span(row_, col_, cols_);
  } else if (mode == 1) {
    erase_span(row_, 0, col_ + 1);
  } else {
    erase_span(row_, 0, cols_);
  }
}

void Terminal::erase_display(int mode) {
  if (mode == 0) {
    erase_line(0);
    for (int r = row_ + 1; r < rows_; r++) {
      erase_span(r, 0, cols_);
    }
  } else if (mode == 1) {
    for (int r = 0; r < row_; r++) {
      erase_span(r, 0, cols_);
    }
    erase_line(1);
  } else {
    for (int r = 0; r < rows_; r++) {
      erase_span(r, 0, cols_);
    }
  }
}

void Terminal::sgr() {
  if (nparams_ == 0) {
    reset_attributes();
    return;
  }
  for (int i = 0; i < nparams_; i++) {
    int v = params_[i] < 0 ? 0 : params_[i];
    if (v == 0) {
      reset_attributes();
    } else if (v == 7) {
      inverse_ = true;
    } else if (v == 27) {
      inverse_ = false;
    } else if (v >= 30 && v <= 37) {
      fg_ = static_cast<uint8_t>(v - 30);
    } else if (v == 39) {
      fg_ = kDefaultFg;
    } else if (v >= 40 && v <= 47) {
      bg_ = static_cast<uint8_t>(v - 40);
    } else if (v == 49) {
      bg_ = kDefaultBg;
    } else if (v >= 90 && v <= 97) {
      fg_ = static_cast<uint8_t>(8 + v - 90);
    } else if (v >= 100 && v <= 107) {
      bg_ = static_cast<uint8_t>(8 + v - 100);
    }
  }
}

void Terminal::reset_attributes() {
  fg_ = kDefaultFg;
  bg_ = kDefaultBg;
  inverse_ = false;
}

void Terminal::full_reset() {
  state_ = State::Ground;
  nparams_ = 0;
  param_ = -1;
  private_ = false;
  reset_attributes();
  row_ = 0;
  col_ = 0;
  saved_row_ = 0;
  saved_col_ = 0;
  reply_.clear();
  for (Cell& cell : cells_) {
    cell = Cell{};
  }
  mark_all();
}

void Terminal::put(uint8_t c) {
  if (col_ >= cols_) {
    col_ = 0;
    newline();
  }
  uint8_t fg = inverse_ ? bg_ : fg_;
  uint8_t bg = inverse_ ? fg_ : bg_;
  at(row_, col_) = Cell{c, fg, bg};
  touch(row_);
  col_++;
}

void Terminal::newline() {
  if (row_ == rows_ - 1) {
    scroll();
  } else {
    row_++;
  }
}

void Terminal::scroll() {
  if (static_cast<int>(history_.size()) >= kScrollback) {
    history_.erase(history_.begin());
    if (view_ > 0) {
      view_--;
    }
  }
  history_.emplace_back(cells_.begin(), cells_.begin() + cols_);
  // A view above the live end stays on the same lines as one more row
  // joins the history above it.
  if (view_ > 0) {
    view_++;
  }
  if (view_ > static_cast<int>(history_.size())) {
    view_ = static_cast<int>(history_.size());
  }
  size_t row_bytes = static_cast<size_t>(cols_);
  for (int r = 1; r < rows_; r++) {
    std::memmove(&cells_[static_cast<size_t>(r - 1) * row_bytes],
                 &cells_[static_cast<size_t>(r) * row_bytes],
                 row_bytes * sizeof(Cell));
  }
  erase_span(rows_ - 1, 0, cols_);
  mark_all();
}

Terminal::BarGeom Terminal::bar_geom() const {
  BarGeom bar;
  const int cell_px = kCell * scale_;
  bar.x = cols_ * cell_px;
  bar.height = rows_ * cell_px;
  const int total =
      static_cast<int>(history_.size()) + std::max(rows_, 1);
  bar.thumb_h = bar.height * std::max(rows_, 1) / std::max(total, 1);
  if (bar.thumb_h < cell_px) {
    bar.thumb_h = cell_px;
  }
  if (bar.thumb_h > bar.height) {
    bar.thumb_h = bar.height;
  }
  bar.travel = bar.height - bar.thumb_h;
  bar.max_view = static_cast<int>(history_.size());
  if (bar.max_view == 0 || bar.travel == 0) {
    bar.thumb_y = 0;
  } else {
    bar.thumb_y = bar.travel * (bar.max_view - view_) / bar.max_view;
  }
  return bar;
}

Cell Terminal::cell_at_view(int r, int c) const {
  const int live = r - view_;
  if (live >= 0 && live < rows_ && c >= 0 && c < cols_) {
    return at(live, c);
  }
  const int hi = static_cast<int>(history_.size()) + live;
  if (hi < 0 || hi >= static_cast<int>(history_.size()) || c < 0) {
    return blank_;
  }
  const std::vector<Cell>& line = history_[static_cast<size_t>(hi)];
  if (c >= static_cast<int>(line.size())) {
    return blank_;
  }
  return line[static_cast<size_t>(c)];
}

bool Terminal::scroll_view(int delta) {
  int next = view_ + delta;
  if (next < 0) {
    next = 0;
  }
  const int max_view = static_cast<int>(history_.size());
  if (next > max_view) {
    next = max_view;
  }
  if (next == view_) {
    return false;
  }
  view_ = next;
  mark_all();
  return true;
}

void Terminal::paint_bar(std::span<uint8_t> pixels) const {
  const BarGeom bar = bar_geom();
  if (bar.height <= 0 || stride_ < 4) {
    return;
  }
  const int buf_w = static_cast<int>(stride_ / 4);
  const int buf_h =
      static_cast<int>(pixels.size() / static_cast<size_t>(stride_));
  int x0 = bar.x;
  int w = buf_w - x0;
  if (w > kScrollBarPx) {
    w = kScrollBarPx;
  }
  if (x0 < 0 || w <= 0 || x0 >= buf_w) {
    return;
  }
  const uint32_t track = to_fb(0x00202830);
  const uint32_t thumb = to_fb(dragging_ ? 0x00e8eef4 : 0x00a0a8b0);
  const int height = std::min(bar.height, buf_h);
  for (int y = 0; y < height; y++) {
    const bool on_thumb = y >= bar.thumb_y && y < bar.thumb_y + bar.thumb_h;
    const uint32_t color = on_thumb ? thumb : track;
    uint8_t* dst = pixels.data() + static_cast<size_t>(y) * stride_ +
                   static_cast<size_t>(x0) * 4;
    for (int x = 0; x < w; x++) {
      std::memcpy(dst + static_cast<size_t>(x) * 4, &color, 4);
    }
  }
}

bool Terminal::on_pointer(int x, int y, int button, bool pressed) {
  if (button == 4) {
    return scroll_view(3);
  }
  if (button == 5) {
    return scroll_view(-3);
  }
  if (button != 1) {
    return false;
  }
  if (!pressed) {
    const bool was = dragging_;
    dragging_ = false;
    if (was) {
      bar_dirty_ = true;
    }
    return was;
  }
  const BarGeom bar = bar_geom();
  if (x < bar.x) {
    return false;
  }
  if (bar.max_view == 0) {
    return false;
  }
  if (y < 0) {
    y = 0;
  }
  if (y >= bar.thumb_y && y < bar.thumb_y + bar.thumb_h) {
    dragging_ = true;
    drag_y_ = y;
    drag_view_ = view_;
    bar_dirty_ = true;
    return true;
  }
  const int page = std::max(1, rows_ - 1);
  if (y < bar.thumb_y) {
    return scroll_view(page);
  }
  return scroll_view(-page);
}

bool Terminal::on_motion(int y) {
  if (!dragging_) {
    return false;
  }
  const BarGeom bar = bar_geom();
  if (bar.travel <= 0 || bar.max_view == 0) {
    return false;
  }
  if (y < 0) {
    y = 0;
  }
  if (y >= bar.height) {
    y = bar.height - 1;
  }
  const int dview = -((y - drag_y_) * bar.max_view) / bar.travel;
  int next = drag_view_ + dview;
  if (next < 0) {
    next = 0;
  }
  if (next > bar.max_view) {
    next = bar.max_view;
  }
  if (next == view_) {
    return false;
  }
  view_ = next;
  mark_all();
  return true;
}

}  // namespace dave_terminal
