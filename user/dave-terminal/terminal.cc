// SPDX-License-Identifier: Apache-2.0

#include "terminal.h"

#include "font_ptmono.h"
#include "lib/acs_box.h"

#include <time.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace dave_terminal {
namespace {

constexpr int kScrollback = 500;
constexpr uint64_t kMultiClickMs = 400;

enum class GlyphClass { Word, Space, Other };

GlyphClass glyph_class(const Cell& cell) {
  if (cell.acs != 0) {
    return GlyphClass::Other;
  }
  const uint8_t ch = cell.ch;
  if (ch <= ' ') {
    return GlyphClass::Space;
  }
  if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
      (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-' || ch == '.' ||
      ch == '/' || ch == '+' || ch == '@') {
    return GlyphClass::Word;
  }
  return GlyphClass::Other;
}

bool same_span(const Cell& origin, const Cell& other) {
  const GlyphClass k = glyph_class(origin);
  if (k == GlyphClass::Other) {
    return other.ch == origin.ch && other.acs == origin.acs;
  }
  return glyph_class(other) == k;
}

uint64_t mono_ms() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1000u +
         static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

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

size_t Terminal::feed(std::span<const uint8_t> bytes, int max_new_scrolls) {
  if (has_sel_ && !selecting_) {
    clear_selection();
  }
  int before = row_;
  int seen = 0;
  int prev = pending_scroll_;
  size_t i = 0;
  while (i < bytes.size()) {
    step(bytes[i]);
    i++;
    if (max_new_scrolls < 0) {
      continue;
    }
    // This byte forced a full repaint. Further bytes would only make the
    // frame slower; the pty still has the rest. A repaint that was already
    // pending still consumes the chunk, since the cost is already paid.
    if (prev >= 0 && pending_scroll_ < 0) {
      break;
    }
    if (pending_scroll_ > prev) {
      seen += pending_scroll_ - prev;
      prev = pending_scroll_;
      if (seen >= max_new_scrolls) {
        break;
      }
    }
  }
  touch(before);
  touch(row_);
  return i;
}

void Terminal::set_scale(int scale) {
  if (scale < 1) {
    scale = 1;
  }
  scale_ = scale;
}

bool Terminal::draw(std::span<uint8_t> pixels) {
  bool damaged = false;
  const int cw = cell_w();
  const int ch = cell_h();
  const int text_h = rows_ * ch;
  // A scroll moves every visible row. The compositor only copies the
  // rectangle we report, so that rectangle has to cover the whole grid
  // or the screen stays put. Rows that merely moved are slid in the
  // buffer; rows that changed are rasterized below.
  const bool cover_all = pending_scroll_ != 0;
  if (pending_scroll_ < 0 || pending_scroll_ >= rows_) {
    for (size_t r = 0; r < dirty_.size(); r++) {
      dirty_[r] = true;
    }
  } else if (pending_scroll_ > 0 && stride_ > 0 && text_h > 0 &&
             pixels.size() >= static_cast<size_t>(text_h) * stride_) {
    const int shift = pending_scroll_ * ch;
    std::memmove(pixels.data(),
                 pixels.data() + static_cast<size_t>(shift) * stride_,
                 static_cast<size_t>(text_h - shift) * stride_);
    const int old_cursor = last_cursor_vp_ - pending_scroll_;
    if (old_cursor >= 0 && old_cursor < rows_) {
      dirty_[static_cast<size_t>(old_cursor)] = true;
    }
  } else if (pending_scroll_ > 0) {
    for (size_t r = 0; r < dirty_.size(); r++) {
      dirty_[r] = true;
    }
  }
  pending_scroll_ = 0;
  const int cursor_now = row_ + view_;
  if (cursor_now >= 0 && cursor_now < rows_) {
    dirty_[static_cast<size_t>(cursor_now)] = true;
  }
  int min_r = rows_;
  int max_r = -1;
  for (int r = 0; r < rows_; r++) {
    if (!dirty_[static_cast<size_t>(r)]) {
      continue;
    }
    damaged = true;
    if (r < min_r) {
      min_r = r;
    }
    if (r > max_r) {
      max_r = r;
    }
    int cursor_col = std::min(col_, cols_ - 1);
    const int cursor_vp = row_ + view_;
    const int abs_r = static_cast<int>(history_.size()) - view_ + r;
    const uint32_t sel_fg = to_fb(0x00ffffff);
    const uint32_t sel_bg = to_fb(0x00305080);
    const FontFace& face = font_for_scale(scale_);
    for (int py = 0; py < ch; py++) {
      uint8_t* dst =
          pixels.data() + static_cast<size_t>(r * ch + py) * stride_;
      auto* row32 = reinterpret_cast<uint32_t*>(dst);
      for (int c = 0; c < cols_; c++) {
        const Cell cell = cell_at_view(r, c);
        bool cursor = r == cursor_vp && c == cursor_col;
        uint32_t fg = palette_[cell.fg & 15];
        uint32_t bg = palette_[cell.bg & 15];
        if (in_selection(abs_r, c)) {
          fg = sel_fg;
          bg = sel_bg;
        } else if (cursor) {
          uint32_t t = fg;
          fg = bg;
          bg = t;
        }
        uint8_t acs_row[32];
        const uint8_t* grow = nullptr;
        if (cell.acs != 0 && acs_is_box(cell.ch) && cw <= 32) {
          for (int px = 0; px < cw; px++) {
            acs_row[px] = acs_pixel(cell.ch, cw, ch, px, py);
          }
          grow = acs_row;
        } else {
          const uint8_t gch =
              cell.acs != 0 ? acs_ascii(cell.ch) : cell.ch;
          grow = glyph_bitmap(face, gch) + py * cw;
        }
        const uint32_t rb_bg = bg & 0x00ff00ffu;
        const uint32_t g_bg = bg & 0x0000ff00u;
        const uint32_t rb_fg = fg & 0x00ff00ffu;
        const uint32_t g_fg = fg & 0x0000ff00u;
        uint32_t* out = row32 + static_cast<size_t>(c * cw);
        for (int px = 0; px < cw; px++) {
          const uint8_t a = grow[px];
          if (a == 0) {
            out[px] = bg;
          } else if (a == 255) {
            out[px] = fg;
          } else {
            const uint32_t inv = 256u - a;
            out[px] = (((rb_fg * a + rb_bg * inv) >> 8) & 0x00ff00ffu) |
                      (((g_fg * a + g_bg * inv) >> 8) & 0x0000ff00u);
          }
        }
      }
    }
    dirty_[static_cast<size_t>(r)] = false;
  }
  const int cursor_vp = row_ + view_;
  last_cursor_vp_ = cursor_vp;
  update_n_ = 0;
  if (cover_all && text_h > 0) {
    updates_[0].x = 0;
    updates_[0].y = 0;
    updates_[0].w = cols_ * cw;
    updates_[0].h = text_h;
    update_n_ = 1;
  } else if (damaged && min_r <= max_r) {
    updates_[0].x = 0;
    updates_[0].y = min_r * ch;
    updates_[0].w = cols_ * cw;
    updates_[0].h = (max_r - min_r + 1) * ch;
    update_n_ = 1;
  }
  const bool bar_changed =
      bar_dirty_ || cover_all || history_.size() != last_bar_hist_ ||
      view_ != last_bar_view_ || rows_ != last_bar_rows_;
  if (bar_changed) {
    paint_bar(pixels);
    bar_dirty_ = false;
    last_bar_hist_ = history_.size();
    last_bar_view_ = view_;
    last_bar_rows_ = rows_;
    damaged = true;
    const int bar_x = cols_ * cw;
    if (update_n_ == 1 && updates_[0].y == 0 && updates_[0].h >= text_h) {
      updates_[0].w = bar_x + kScrollBarPx;
    } else if (update_n_ < 2) {
      updates_[update_n_].x = bar_x;
      updates_[update_n_].y = 0;
      updates_[update_n_].w = kScrollBarPx;
      updates_[update_n_].h = text_h;
      update_n_++;
    }
  }
  return damaged;
}

void Terminal::mark_all() {
  for (size_t r = 0; r < dirty_.size(); r++) {
    dirty_[r] = true;
  }
  pending_scroll_ = -1;
}

int Terminal::take_updates(UpdateRect out[2]) const {
  const int n = update_n_;
  for (int i = 0; i < n; i++) {
    out[i] = updates_[i];
  }
  return n;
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
  pending_scroll_ = -1;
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
  selecting_ = false;
  if (sel_a_col_ >= cols_) {
    sel_a_col_ = cols_ - 1;
  }
  if (sel_b_col_ >= cols_) {
    sel_b_col_ = cols_ - 1;
  }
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
    case State::Charset:
      if (c == '0') {
        g0_acs_ = true;
      } else if (c == 'B') {
        g0_acs_ = false;
      }
      state_ = State::Ground;
      return;
    case State::Csi:
      if (c == 0x1b) {
        state_ = State::Escape;
        nparams_ = 0;
        param_ = -1;
        private_ = false;
        return;
      }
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
    case 0x0e:
      acs_ = true;
      return;
    case 0x0f:
      acs_ = false;
      return;
    default:
      break;
  }
  if (c >= 0x20 && c < 0x7f) {
    put(c);
  }
}

void Terminal::escape(uint8_t c) {
  if (c == 0x1b) {
    return;
  }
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
  if (c == '(') {
    state_ = State::Charset;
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
  acs_ = false;
  g0_acs_ = false;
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
  at(row_, col_) = Cell{c, fg, bg, static_cast<uint8_t>((acs_ || g0_acs_) ? 1 : 0)};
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
    history_.pop_front();
    if (has_sel_ || selecting_) {
      sel_a_row_--;
      sel_b_row_--;
      if (sel_a_row_ < 0 || sel_b_row_ < 0) {
        clear_selection();
      }
    }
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
  // Following the live end: shift the dirty flags with the cells and let
  // draw() slide the pixels. Anything else repaints the grid.
  if (view_ != 0 || pending_scroll_ < 0) {
    mark_all();
    return;
  }
  for (int r = 1; r < rows_; r++) {
    const bool below = static_cast<bool>(dirty_[static_cast<size_t>(r)]);
    dirty_[static_cast<size_t>(r - 1)] = below;
  }
  if (rows_ > 0) {
    dirty_[static_cast<size_t>(rows_ - 1)] = true;
  }
  pending_scroll_++;
}

Terminal::BarGeom Terminal::bar_geom() const {
  BarGeom bar;
  const int ch = cell_h();
  bar.x = cols_ * cell_w();
  bar.height = rows_ * ch;
  const int total =
      static_cast<int>(history_.size()) + std::max(rows_, 1);
  bar.thumb_h = bar.height * std::max(rows_, 1) / std::max(total, 1);
  if (bar.thumb_h < ch) {
    bar.thumb_h = ch;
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

Cell Terminal::cell_abs(int abs_row, int col) const {
  if (col < 0) {
    return blank_;
  }
  const int hist = static_cast<int>(history_.size());
  if (abs_row < hist) {
    if (abs_row < 0) {
      return blank_;
    }
    const std::vector<Cell>& line = history_[static_cast<size_t>(abs_row)];
    if (col >= static_cast<int>(line.size())) {
      return blank_;
    }
    return line[static_cast<size_t>(col)];
  }
  const int live = abs_row - hist;
  if (live < 0 || live >= rows_ || col >= cols_) {
    return blank_;
  }
  return at(live, col);
}

bool Terminal::cell_from_px(int x, int y, int* abs_row, int* col) const {
  const int cw = cell_w();
  const int ch = cell_h();
  if (cw <= 0 || ch <= 0 || cols_ <= 0 || rows_ <= 0) {
    return false;
  }
  const int grid_w = cols_ * cw;
  const int grid_h = rows_ * ch;
  if (x < 0) {
    x = 0;
  }
  if (y < 0) {
    y = 0;
  }
  if (x >= grid_w) {
    x = grid_w - 1;
  }
  if (y >= grid_h) {
    y = grid_h - 1;
  }
  int c = x / cw;
  int r = y / ch;
  if (c >= cols_) {
    c = cols_ - 1;
  }
  if (r >= rows_) {
    r = rows_ - 1;
  }
  *col = c;
  *abs_row = static_cast<int>(history_.size()) - view_ + r;
  return true;
}

bool Terminal::in_selection(int abs_row, int col) const {
  if (!has_sel_ || col < 0 || col >= cols_) {
    return false;
  }
  int r0 = sel_a_row_;
  int c0 = sel_a_col_;
  int r1 = sel_b_row_;
  int c1 = sel_b_col_;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) {
    std::swap(r0, r1);
    std::swap(c0, c1);
  }
  if (abs_row < r0 || abs_row > r1) {
    return false;
  }
  if (abs_row == r0 && col < c0) {
    return false;
  }
  if (abs_row == r1 && col > c1) {
    return false;
  }
  return true;
}

std::string Terminal::selection_text() const {
  if (!has_sel_) {
    return {};
  }
  int r0 = sel_a_row_;
  int c0 = sel_a_col_;
  int r1 = sel_b_row_;
  int c1 = sel_b_col_;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) {
    std::swap(r0, r1);
    std::swap(c0, c1);
  }
  std::string out;
  for (int r = r0; r <= r1; r++) {
    const int from = r == r0 ? c0 : 0;
    const int to = r == r1 ? c1 : cols_ - 1;
    std::string line;
    for (int c = from; c <= to; c++) {
      const Cell cell = cell_abs(r, c);
      uint8_t ch = cell.acs != 0 ? acs_ascii(cell.ch) : cell.ch;
      line.push_back(ch >= 32 && ch < 127 ? static_cast<char>(ch) : ' ');
    }
    while (!line.empty() && line.back() == ' ') {
      line.pop_back();
    }
    if (r != r0) {
      out.push_back('\n');
    }
    out += line;
  }
  return out;
}

void Terminal::clear_selection() {
  if (!has_sel_ && !selecting_) {
    return;
  }
  has_sel_ = false;
  selecting_ = false;
  mark_all();
}

void Terminal::store_copy(const std::string& text) {
  if (text.empty()) {
    return;
  }
  clipboard_ = text;
  publish_ = text;
}

void Terminal::span_at(int row, int col, int* c0, int* c1) const {
  if (cols_ <= 0) {
    *c0 = 0;
    *c1 = 0;
    return;
  }
  if (col < 0) {
    col = 0;
  }
  if (col >= cols_) {
    col = cols_ - 1;
  }
  const Cell origin = cell_abs(row, col);
  int a = col;
  int b = col;
  while (a > 0 && same_span(origin, cell_abs(row, a - 1))) {
    a--;
  }
  while (b + 1 < cols_ && same_span(origin, cell_abs(row, b + 1))) {
    b++;
  }
  *c0 = a;
  *c1 = b;
}

bool Terminal::set_sel(int r0, int c0, int r1, int c1) {
  if (has_sel_ && sel_a_row_ == r0 && sel_a_col_ == c0 && sel_b_row_ == r1 &&
      sel_b_col_ == c1) {
    return false;
  }
  has_sel_ = true;
  sel_a_row_ = r0;
  sel_a_col_ = c0;
  sel_b_row_ = r1;
  sel_b_col_ = c1;
  mark_all();
  return true;
}

bool Terminal::select_words(int ar, int ac, int br, int bc) {
  int a0 = 0;
  int a1 = 0;
  int b0 = 0;
  int b1 = 0;
  span_at(ar, ac, &a0, &a1);
  span_at(br, bc, &b0, &b1);
  int r0 = ar;
  int c0 = a0;
  int r1 = br;
  int c1 = b1;
  if (br < ar || (br == ar && b0 < a0)) {
    r0 = br;
    c0 = b0;
    r1 = ar;
    c1 = a1;
  }
  return set_sel(r0, c0, r1, c1);
}

bool Terminal::select_lines(int ar, int br) {
  const int r0 = ar < br ? ar : br;
  const int r1 = ar < br ? br : ar;
  const int last = cols_ > 0 ? cols_ - 1 : 0;
  return set_sel(r0, 0, r1, last);
}

KeyResult Terminal::on_key(uint8_t b) {
  KeyResult out;
  if (key_hold_ == KeyHold::None) {
    if (b != 0x1b) {
      // Return while scrolled into history jumps to the live end so the
      // prompt and the line just submitted are visible.
      if ((b == '\r' || b == '\n') && view_ != 0) {
        view_ = 0;
        mark_all();
        out.redraw = true;
      }
      out.forward.assign(1, static_cast<char>(b));
      return out;
    }
    key_hold_ = KeyHold::Esc;
    key_buf_.assign(1, '\x1b');
    return out;
  }
  key_buf_.push_back(static_cast<char>(b));
  if (key_hold_ == KeyHold::Esc) {
    if (b == '[') {
      key_hold_ = KeyHold::Csi;
      return out;
    }
    out.forward.swap(key_buf_);
    key_hold_ = KeyHold::None;
    return out;
  }
  const bool final_byte = b >= 0x40 && b <= 0x7e;
  if (!final_byte && key_buf_.size() <= 32) {
    return out;
  }
  std::string seq;
  seq.swap(key_buf_);
  key_hold_ = KeyHold::None;
  if (seq == "\x1b[27;6;67~") {
    if (has_sel_) {
      store_copy(selection_text());
    }
    return out;
  }
  if (seq == "\x1b[27;6;88~") {
    if (has_sel_) {
      store_copy(selection_text());
      clear_selection();
      out.redraw = true;
    }
    return out;
  }
  if (seq == "\x1b[27;6;86~") {
    if (!clipboard_.empty()) {
      paste_ = clipboard_;
    }
    return out;
  }
  // xterm larger-vt-font / smaller-vt-font. Shift+keypad plus and minus,
  // plus Ctrl+Shift plus and minus for a keyboard without a pad.
  if (seq == "\x1b[27;2;43~" || seq == "\x1b[27;6;61~") {
    out.font_delta = 1;
    return out;
  }
  if (seq == "\x1b[27;2;45~" || seq == "\x1b[27;6;45~" ||
      seq == "\x1b[27;6;43~") {
    out.font_delta = -1;
    return out;
  }
  out.forward.swap(seq);
  return out;
}

std::string Terminal::flush_key() {
  if (key_hold_ == KeyHold::None) {
    return {};
  }
  key_hold_ = KeyHold::None;
  std::string out;
  out.swap(key_buf_);
  return out;
}

std::string Terminal::take_paste() {
  std::string out;
  out.swap(paste_);
  return out;
}

std::string Terminal::take_publish() {
  std::string out;
  out.swap(publish_);
  return out;
}

void Terminal::adopt_clipboard(std::string text) {
  clipboard_ = std::move(text);
}

bool Terminal::on_pointer(int x, int y, int button, bool pressed) {
  /* davewm turns REL_WHEEL into button 4 (away) / 5 (toward). Only the
   * press edge scrolls; a release must not move the view again. */
  if (button == 4) {
    return pressed ? scroll_view(3) : false;
  }
  if (button == 5) {
    return pressed ? scroll_view(-3) : false;
  }
  if (button == 2 || button == 3) {
    if (pressed && !clipboard_.empty()) {
      paste_ = clipboard_;
    }
    return false;
  }
  if (button != 1) {
    return false;
  }
  if (!pressed) {
    if (selecting_) {
      selecting_ = false;
      bool changed = false;
      const bool bare = sel_kind_ == SelKind::Char && sel_a_row_ == sel_b_row_ &&
                        sel_a_col_ == sel_b_col_;
      if (bare) {
        if (has_sel_) {
          has_sel_ = false;
          changed = true;
        }
      } else if (has_sel_) {
        std::string text = selection_text();
        if (text.empty()) {
          has_sel_ = false;
          changed = true;
        } else {
          store_copy(text);
        }
      }
      if (changed) {
        mark_all();
      }
      return changed;
    }
    const bool was = dragging_;
    dragging_ = false;
    if (was) {
      bar_dirty_ = true;
    }
    return was;
  }
  const BarGeom bar = bar_geom();
  if (x < bar.x) {
    int abs_row = 0;
    int col = 0;
    if (!cell_from_px(x, y, &abs_row, &col)) {
      return false;
    }
    const uint64_t now = mono_ms();
    int count = 1;
    if (now - click_ms_ <= kMultiClickMs && abs_row == click_row_ &&
        col == click_col_) {
      count = click_count_ + 1;
      if (count > 3) {
        count = 1;
      }
    }
    click_count_ = count;
    click_ms_ = now;
    click_row_ = abs_row;
    click_col_ = col;
    anchor_row_ = abs_row;
    anchor_col_ = col;
    if (count == 2) {
      sel_kind_ = SelKind::Word;
      selecting_ = true;
      return select_words(abs_row, col, abs_row, col);
    }
    if (count == 3) {
      sel_kind_ = SelKind::Line;
      selecting_ = true;
      return select_lines(abs_row, abs_row);
    }
    sel_kind_ = SelKind::Char;
    selecting_ = true;
    const bool was = has_sel_;
    has_sel_ = false;
    sel_a_row_ = sel_b_row_ = abs_row;
    sel_a_col_ = sel_b_col_ = col;
    if (was) {
      mark_all();
    }
    return was;
  }
  click_count_ = 0;
  click_row_ = -1;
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

bool Terminal::on_motion(int x, int y) {
  if (selecting_) {
    int abs_row = 0;
    int col = 0;
    if (!cell_from_px(x, y, &abs_row, &col)) {
      return false;
    }
    if (sel_kind_ == SelKind::Word) {
      return select_words(anchor_row_, anchor_col_, abs_row, col);
    }
    if (sel_kind_ == SelKind::Line) {
      return select_lines(anchor_row_, abs_row);
    }
    if (abs_row == sel_b_row_ && col == sel_b_col_) {
      return false;
    }
    sel_b_row_ = abs_row;
    sel_b_col_ = col;
    has_sel_ = sel_a_row_ != sel_b_row_ || sel_a_col_ != sel_b_col_;
    mark_all();
    return true;
  }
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
