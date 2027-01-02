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

constexpr int kScrollback = 10000;
constexpr uint64_t kMultiClickMs = 400;
constexpr uint64_t kSelScrollMs = 50;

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
      swap_rb_(swap_rb),
      scroll_bot_(rows > 0 ? rows - 1 : 0) {
  for (int i = 0; i < 16; i++) {
    palette_[i] = to_fb(kPalette[i]);
  }
  reset_tabs();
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
    uint8_t* const row_px =
        pixels.data() + static_cast<size_t>(r * ch) * stride_;
    for (int c = 0; c < cols_; c++) {
      const Cell cell = cell_at_view(r, c);
      const bool cursor = r == cursor_vp && c == cursor_col;
      const bool bold = (cell.attr & kAttrBold) != 0;
      uint8_t fg_i = cell.fg;
      uint8_t bg_i = cell.bg;
      if ((cell.attr & kAttrInverse) != 0) {
        std::swap(fg_i, bg_i);
      }
      if (bold && fg_i < 8) {
        fg_i = static_cast<uint8_t>(fg_i + 8);
      }
      uint32_t fg = to_fb(xterm_rgb(fg_i));
      uint32_t bg = to_fb(xterm_rgb(bg_i));
      if (in_selection(abs_r, c)) {
        fg = sel_fg;
        bg = sel_bg;
      } else if (cursor && cursor_visible_) {
        std::swap(fg, bg);
      }
      const bool box = cell.acs != 0 && acs_is_box(cell.ch) && cw <= 32;
      const uint8_t* const glyph =
          box ? nullptr
              : glyph_bitmap(face,
                             cell.acs != 0 ? acs_ascii(cell.ch) : cell.ch);
      const uint32_t rb_bg = bg & 0x00ff00ffu;
      const uint32_t g_bg = bg & 0x0000ff00u;
      const uint32_t rb_fg = fg & 0x00ff00ffu;
      const uint32_t g_fg = fg & 0x0000ff00u;
      const bool blank = !box && cell.ch == ' ';
      for (int py = 0; py < ch; py++) {
        auto* out = reinterpret_cast<uint32_t*>(
                        row_px + static_cast<size_t>(py) * stride_) +
                    c * cw;
        const bool underline =
            (cell.attr & kAttrUnderline) != 0 && py >= ch - 2;
        if (underline || blank) {
          std::fill_n(out, cw, underline ? fg : bg);
          continue;
        }
        uint8_t acs_row[32];
        const uint8_t* grow = nullptr;
        if (box) {
          for (int px = 0; px < cw; px++) {
            acs_row[px] = acs_pixel(cell.ch, cw, ch, px, py);
          }
          grow = acs_row;
        } else {
          grow = glyph + py * cw;
        }
        for (int px = 0; px < cw; px++) {
          uint8_t a = grow[px];
          if (bold && px > 0 && grow[px - 1] > a) {
            a = grow[px - 1];
          }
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
  scroll_top_ = 0;
  scroll_bot_ = rows_ - 1;
  reset_tabs();
  if (alt_) {
    main_cells_.assign(static_cast<size_t>(cols) * static_cast<size_t>(rows),
                       Cell{});
    main_row_ = std::min(main_row_, rows_ - 1);
    main_col_ = std::min(main_col_, cols_ - 1);
  }
  for (std::vector<Cell>& line : history_) {
    line.resize(static_cast<size_t>(cols_));
  }
  if (view_ > static_cast<int>(history_.size())) {
    view_ = static_cast<int>(history_.size());
  }
  dragging_ = false;
  selecting_ = false;
  sel_edge_ = SelEdge::Inside;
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
      if (!shift_out_) {
        acs_ = g0_acs_;
      }
      state_ = State::Ground;
      return;
    case State::CharsetG1:
      if (c == '0') {
        g1_acs_ = true;
      } else if (c == 'B') {
        g1_acs_ = false;
      }
      if (shift_out_) {
        acs_ = g1_acs_;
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
    case 0x0b:
    case 0x0c:
      newline();
      return;
    case '\b':
      if (col_ > 0) {
        col_--;
      }
      return;
    case '\t':
      col_ = next_tab(col_);
      return;
    case 0x0e:
      shift_out_ = true;
      acs_ = g1_acs_;
      return;
    case 0x0f:
      shift_out_ = false;
      acs_ = g0_acs_;
      return;
    default:
      break;
  }
  if (c >= 0x80) {
    utf8_byte(c);
    return;
  }
  utf8_left_ = 0;
  if (c >= 0x20 && c < 0x7f) {
    put(c);
  }
}

void Terminal::escape(uint8_t c) {
  utf8_left_ = 0;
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
  if (c == ')') {
    state_ = State::CharsetG1;
    return;
  }
  if (c == 'c') {
    // RIS — full reset (what /bin/reset sends).
    full_reset();
    return;
  }
  if (c == '7') {
    save_cursor();
    return;
  }
  if (c == '8') {
    restore_cursor();
    return;
  }
  if (c == 'D') {
    index();
    return;
  }
  if (c == 'M') {
    reverse_index();
    return;
  }
  if (c == 'E') {
    col_ = 0;
    index();
    return;
  }
  if (c == 'H') {
    if (col_ >= 0 && col_ < static_cast<int>(tabs_.size())) {
      tabs_[static_cast<size_t>(col_)] = 1;
    }
    return;
  }
  if (c == 'Z') {
    reply_ += "\x1b[?1;2c";
    return;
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
    if (private_) {
      csi_private(c);
    } else {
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
      row_ = std::max(origin_ ? scroll_top_ : 0, row_ - param(0, 1));
      return;
    case 'B':
      row_ = std::min(origin_ ? scroll_bot_ : rows_ - 1, row_ + param(0, 1));
      return;
    case 'C':
      col_ = std::min(cols_ - 1, col_ + param(0, 1));
      return;
    case 'D':
      col_ = std::max(0, col_ - param(0, 1));
      return;
    case 'E':
      row_ = std::min(rows_ - 1, row_ + param(0, 1));
      col_ = 0;
      return;
    case 'F':
      row_ = std::max(0, row_ - param(0, 1));
      col_ = 0;
      return;
    case 'G':
      col_ = std::clamp(param(0, 1) - 1, 0, cols_ - 1);
      return;
    case 'H':
    case 'f': {
      int r = param(0, 1) - 1;
      int c = param(1, 1) - 1;
      if (origin_) {
        r += scroll_top_;
        row_ = std::clamp(r, scroll_top_, scroll_bot_);
      } else {
        row_ = std::clamp(r, 0, rows_ - 1);
      }
      col_ = std::clamp(c, 0, cols_ - 1);
      return;
    }
    case 'J':
      erase_display(param(0, 0));
      return;
    case 'K':
      erase_line(param(0, 0));
      return;
    case 'L':
      insert_lines(param(0, 1));
      return;
    case 'M':
      delete_lines(param(0, 1));
      return;
    case 'P':
      delete_chars(param(0, 1));
      return;
    case 'S':
      for (int i = 0; i < param(0, 1); i++) {
        scroll_up(scroll_top_, scroll_bot_, false);
      }
      return;
    case 'T':
      for (int i = 0; i < param(0, 1); i++) {
        scroll_down(scroll_top_, scroll_bot_);
      }
      return;
    case 'X':
      erase_chars(param(0, 1));
      return;
    case '@':
      insert_chars(param(0, 1));
      return;
    case 'd': {
      int r = param(0, 1) - 1;
      if (origin_) {
        r += scroll_top_;
        row_ = std::clamp(r, scroll_top_, scroll_bot_);
      } else {
        row_ = std::clamp(r, 0, rows_ - 1);
      }
      return;
    }
    case 'g':
      if (param(0, 0) == 3) {
        std::fill(tabs_.begin(), tabs_.end(), 0);
      } else if (col_ >= 0 && col_ < static_cast<int>(tabs_.size())) {
        tabs_[static_cast<size_t>(col_)] = 0;
      }
      return;
    case 'm':
      sgr();
      return;
    case 'r': {
      int top = param(0, 1) - 1;
      int bot = param(1, rows_) - 1;
      if (top < 0) {
        top = 0;
      }
      if (bot >= rows_) {
        bot = rows_ - 1;
      }
      if (top < bot) {
        scroll_top_ = top;
        scroll_bot_ = bot;
        row_ = origin_ ? scroll_top_ : 0;
        col_ = 0;
      }
      return;
    }
    case 's':
      save_cursor();
      return;
    case 'u':
      restore_cursor();
      return;
    case 'n':
      if (param(0, 0) == 5) {
        reply_ += "\x1b[0n";
      } else if (param(0, 0) == 6) {
        const int r = origin_ ? row_ - scroll_top_ + 1 : row_ + 1;
        reply_ += "\x1b[" + std::to_string(r) + ";" +
                  std::to_string(col_ + 1) + "R";
      }
      return;
    case 'c':
      reply_ += "\x1b[?1;2c";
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

void Terminal::csi_private(uint8_t final) {
  if (final != 'h' && final != 'l') {
    return;
  }
  const bool on = final == 'h';
  if (nparams_ == 0) {
    set_mode(param(0, 0), on);
    return;
  }
  for (int i = 0; i < nparams_; i++) {
    set_mode(params_[i] < 0 ? 0 : params_[i], on);
  }
}

void Terminal::erase_span(int r, int from, int to) {
  const Cell blank = blank_cell();
  for (int c = std::max(0, from); c < std::min(cols_, to); c++) {
    at(r, c) = blank;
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
  } else if (mode == 3) {
    // xterm ED 3: erase the scrollback buffer.
    history_.clear();
    view_ = 0;
    pending_scroll_ = 0;
    clear_selection();
    mark_all();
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
    } else if (v == 1) {
      attr_ = static_cast<uint8_t>(attr_ | kAttrBold);
    } else if (v == 4) {
      attr_ = static_cast<uint8_t>(attr_ | kAttrUnderline);
    } else if (v == 7) {
      inverse_ = true;
      attr_ = static_cast<uint8_t>(attr_ | kAttrInverse);
    } else if (v == 22) {
      attr_ = static_cast<uint8_t>(attr_ & ~kAttrBold);
    } else if (v == 24) {
      attr_ = static_cast<uint8_t>(attr_ & ~kAttrUnderline);
    } else if (v == 27) {
      inverse_ = false;
      attr_ = static_cast<uint8_t>(attr_ & ~kAttrInverse);
    } else if (v >= 30 && v <= 37) {
      fg_ = static_cast<uint8_t>(v - 30);
    } else if (v == 38 && i + 2 < nparams_ && params_[i + 1] == 5) {
      fg_ = static_cast<uint8_t>(
          std::clamp(params_[i + 2] < 0 ? 0 : params_[i + 2], 0, 255));
      i += 2;
    } else if (v == 39) {
      fg_ = kDefaultFg;
    } else if (v >= 40 && v <= 47) {
      bg_ = static_cast<uint8_t>(v - 40);
    } else if (v == 48 && i + 2 < nparams_ && params_[i + 1] == 5) {
      bg_ = static_cast<uint8_t>(
          std::clamp(params_[i + 2] < 0 ? 0 : params_[i + 2], 0, 255));
      i += 2;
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
  attr_ = 0;
  inverse_ = false;
}

void Terminal::full_reset() {
  state_ = State::Ground;
  nparams_ = 0;
  param_ = -1;
  private_ = false;
  utf8_left_ = 0;
  utf8_cp_ = 0;
  reset_attributes();
  acs_ = false;
  g0_acs_ = false;
  g1_acs_ = true;
  shift_out_ = false;
  wrap_ = true;
  origin_ = false;
  app_cursor_ = false;
  cursor_visible_ = true;
  bracket_paste_ = false;
  if (alt_) {
    leave_alt();
  }
  scroll_top_ = 0;
  scroll_bot_ = rows_ - 1;
  reset_tabs();
  row_ = 0;
  col_ = 0;
  saved_row_ = 0;
  saved_col_ = 0;
  saved_fg_ = kDefaultFg;
  saved_bg_ = kDefaultBg;
  saved_attr_ = 0;
  saved_acs_ = false;
  saved_g0_acs_ = false;
  saved_g1_acs_ = true;
  saved_shift_out_ = false;
  reply_.clear();
  history_.clear();
  view_ = 0;
  pending_scroll_ = 0;
  clear_selection();
  for (Cell& cell : cells_) {
    cell = Cell{};
  }
  mark_all();
}

void Terminal::put(uint8_t c) {
  if (col_ >= cols_) {
    if (wrap_) {
      col_ = 0;
      newline();
    } else {
      col_ = cols_ - 1;
    }
  }
  uint8_t attr = attr_;
  if (inverse_) {
    attr = static_cast<uint8_t>(attr | kAttrInverse);
  }
  at(row_, col_) = Cell{c, fg_, bg_, static_cast<uint8_t>(acs_ ? 1 : 0), attr};
  touch(row_);
  if (col_ < cols_ - 1 || wrap_) {
    col_++;
  }
}

void Terminal::put_acs(uint8_t c) {
  const bool saved = acs_;
  acs_ = true;
  put(c);
  acs_ = saved;
}

void Terminal::utf8_byte(uint8_t c) {
  if (utf8_left_ > 0 && (c & 0xc0) == 0x80) {
    utf8_cp_ = (utf8_cp_ << 6) | (c & 0x3fu);
    utf8_left_--;
    if (utf8_left_ == 0) {
      const uint8_t acs = utf8_box_acs(utf8_cp_);
      if (acs != 0) {
        put_acs(acs);
      } else {
        put('?');
      }
    }
    return;
  }
  utf8_left_ = 0;
  if ((c & 0xe0) == 0xc0) {
    utf8_cp_ = c & 0x1fu;
    utf8_left_ = 1;
    return;
  }
  if ((c & 0xf0) == 0xe0) {
    utf8_cp_ = c & 0x0fu;
    utf8_left_ = 2;
    return;
  }
  if ((c & 0xf8) == 0xf0) {
    utf8_cp_ = c & 0x07u;
    utf8_left_ = 3;
    return;
  }
  put('?');
}

void Terminal::newline() { index(); }

void Terminal::index() {
  if (row_ == scroll_bot_) {
    const bool hist = !alt_ && scroll_top_ == 0 && scroll_bot_ == rows_ - 1;
    scroll_up(scroll_top_, scroll_bot_, hist);
  } else if (row_ < rows_ - 1) {
    row_++;
  }
}

void Terminal::reverse_index() {
  if (row_ == scroll_top_) {
    scroll_down(scroll_top_, scroll_bot_);
  } else if (row_ > 0) {
    row_--;
  }
}

void Terminal::scroll() {
  scroll_up(0, rows_ - 1, !alt_);
}

void Terminal::scroll_up(int top, int bot, bool to_history) {
  if (top < 0 || bot >= rows_ || top >= bot) {
    return;
  }
  if (to_history) {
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
    if (view_ > 0) {
      view_++;
    }
    if (view_ > static_cast<int>(history_.size())) {
      view_ = static_cast<int>(history_.size());
    }
  }
  size_t row_bytes = static_cast<size_t>(cols_);
  for (int r = top; r < bot; r++) {
    std::memmove(&cells_[static_cast<size_t>(r) * row_bytes],
                 &cells_[static_cast<size_t>(r + 1) * row_bytes],
                 row_bytes * sizeof(Cell));
  }
  erase_span(bot, 0, cols_);
  if (to_history && view_ == 0 && pending_scroll_ >= 0) {
    for (int r = 1; r < rows_; r++) {
      const bool below = static_cast<bool>(dirty_[static_cast<size_t>(r)]);
      dirty_[static_cast<size_t>(r - 1)] = below;
    }
    dirty_[static_cast<size_t>(rows_ - 1)] = true;
    pending_scroll_++;
    return;
  }
  mark_all();
}

void Terminal::scroll_down(int top, int bot) {
  if (top < 0 || bot >= rows_ || top >= bot) {
    return;
  }
  size_t row_bytes = static_cast<size_t>(cols_);
  for (int r = bot; r > top; r--) {
    std::memmove(&cells_[static_cast<size_t>(r) * row_bytes],
                 &cells_[static_cast<size_t>(r - 1) * row_bytes],
                 row_bytes * sizeof(Cell));
  }
  erase_span(top, 0, cols_);
  mark_all();
}

void Terminal::insert_chars(int n) {
  if (n < 1 || row_ < 0 || row_ >= rows_) {
    return;
  }
  if (n > cols_ - col_) {
    n = cols_ - col_;
  }
  for (int c = cols_ - 1; c >= col_ + n; c--) {
    at(row_, c) = at(row_, c - n);
  }
  erase_span(row_, col_, col_ + n);
}

void Terminal::delete_chars(int n) {
  if (n < 1 || row_ < 0 || row_ >= rows_) {
    return;
  }
  if (n > cols_ - col_) {
    n = cols_ - col_;
  }
  for (int c = col_; c < cols_ - n; c++) {
    at(row_, c) = at(row_, c + n);
  }
  erase_span(row_, cols_ - n, cols_);
}

void Terminal::insert_lines(int n) {
  if (n < 1 || row_ < scroll_top_ || row_ > scroll_bot_) {
    return;
  }
  for (int i = 0; i < n && row_ <= scroll_bot_; i++) {
    scroll_down(row_, scroll_bot_);
  }
}

void Terminal::delete_lines(int n) {
  if (n < 1 || row_ < scroll_top_ || row_ > scroll_bot_) {
    return;
  }
  for (int i = 0; i < n && row_ <= scroll_bot_; i++) {
    scroll_up(row_, scroll_bot_, false);
  }
}

void Terminal::erase_chars(int n) {
  if (n < 1) {
    return;
  }
  erase_span(row_, col_, col_ + n);
}

void Terminal::set_mode(int mode, bool on) {
  switch (mode) {
    case 1:
      app_cursor_ = on;
      return;
    case 6:
      origin_ = on;
      row_ = origin_ ? scroll_top_ : 0;
      col_ = 0;
      return;
    case 7:
      wrap_ = on;
      return;
    case 25:
      cursor_visible_ = on;
      mark_all();
      return;
    case 47:
    case 1047:
    case 1049:
      if (on) {
        enter_alt();
      } else {
        leave_alt();
      }
      return;
    case 2004:
      bracket_paste_ = on;
      return;
    default:
      return;
  }
}

void Terminal::enter_alt() {
  if (alt_) {
    return;
  }
  save_cursor();
  main_cells_ = cells_;
  main_row_ = row_;
  main_col_ = col_;
  alt_ = true;
  view_ = 0;
  for (Cell& cell : cells_) {
    cell = Cell{};
  }
  row_ = 0;
  col_ = 0;
  mark_all();
}

void Terminal::leave_alt() {
  if (!alt_) {
    return;
  }
  alt_ = false;
  if (static_cast<int>(main_cells_.size()) == cols_ * rows_) {
    cells_ = main_cells_;
  }
  row_ = main_row_;
  col_ = main_col_;
  clamp_cursor();
  restore_cursor();
  mark_all();
}

void Terminal::save_cursor() {
  saved_row_ = row_;
  saved_col_ = col_;
  saved_fg_ = fg_;
  saved_bg_ = bg_;
  saved_attr_ = attr_;
  saved_acs_ = acs_;
  saved_g0_acs_ = g0_acs_;
  saved_g1_acs_ = g1_acs_;
  saved_shift_out_ = shift_out_;
}

void Terminal::restore_cursor() {
  row_ = saved_row_;
  col_ = saved_col_;
  fg_ = saved_fg_;
  bg_ = saved_bg_;
  attr_ = saved_attr_;
  inverse_ = (attr_ & kAttrInverse) != 0;
  acs_ = saved_acs_;
  g0_acs_ = saved_g0_acs_;
  g1_acs_ = saved_g1_acs_;
  shift_out_ = saved_shift_out_;
  clamp_cursor();
}

void Terminal::reset_tabs() {
  tabs_.assign(static_cast<size_t>(std::max(cols_, 0)), 0);
  for (int c = 0; c < cols_; c += 8) {
    tabs_[static_cast<size_t>(c)] = 1;
  }
}

int Terminal::next_tab(int col) const {
  for (int c = col + 1; c < cols_; c++) {
    if (c < static_cast<int>(tabs_.size()) && tabs_[static_cast<size_t>(c)] != 0) {
      return c;
    }
  }
  return cols_ > 0 ? cols_ - 1 : 0;
}

Cell Terminal::blank_cell() const {
  Cell cell;
  cell.bg = bg_;
  return cell;
}

void Terminal::clamp_cursor() {
  if (row_ < 0) {
    row_ = 0;
  }
  if (col_ < 0) {
    col_ = 0;
  }
  if (rows_ > 0 && row_ >= rows_) {
    row_ = rows_ - 1;
  }
  if (cols_ > 0 && col_ >= cols_) {
    col_ = cols_ - 1;
  }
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
  sel_edge_ = SelEdge::Inside;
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

bool Terminal::extend_selection(int abs_row, int col) {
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

int Terminal::rows_outside() const {
  const int ch = cell_h();
  const int grid_h = rows_ * ch;
  int outside = 0;
  if (sel_edge_ == SelEdge::Above) {
    if (sel_py_ < 0) {
      outside = -sel_py_;
    }
  } else if (grid_h > 0 && sel_py_ >= grid_h) {
    outside = sel_py_ - (grid_h - 1);
  }
  if (ch <= 0) {
    return 1;
  }
  int rows_out = 1 + outside / ch;
  if (rows_out > 32) {
    rows_out = 32;
  }
  return rows_out;
}

int Terminal::selection_wake_ms() const {
  if (!selecting_ || sel_edge_ == SelEdge::Inside) {
    return static_cast<int>(kSelScrollMs);
  }
  const int rows_out = rows_outside();
  int delay = static_cast<int>(kSelScrollMs);
  if (rows_out > 1) {
    delay /= rows_out;
  }
  if (delay < 8) {
    delay = 8;
  }
  return delay;
}

bool Terminal::scroll_selection() {
  if (!selecting_ || sel_edge_ == SelEdge::Inside || rows_ <= 0) {
    return false;
  }
  const uint64_t now = mono_ms();
  const uint64_t wait = static_cast<uint64_t>(selection_wake_ms());
  if (sel_scroll_ms_ != 0 && now - sel_scroll_ms_ < wait) {
    return false;
  }
  int rows_out = rows_outside();
  int n = rows_out * rows_out;
  int cap = rows_ * 8;
  if (cap < 1) {
    cap = 1;
  }
  if (n > cap) {
    n = cap;
  }
  const int delta = sel_edge_ == SelEdge::Above ? n : -n;
  if (!scroll_view(delta)) {
    return false;
  }
  sel_scroll_ms_ = now;
  const int grid_h = rows_ * cell_h();
  const int y = sel_edge_ == SelEdge::Above || grid_h <= 0 ? 0 : grid_h - 1;
  int abs_row = 0;
  int col = 0;
  if (cell_from_px(sel_px_, y, &abs_row, &col)) {
    (void)extend_selection(abs_row, col);
  }
  return true;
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
  if (app_cursor_ && seq.size() == 3 && seq[0] == '\x1b' && seq[1] == '[') {
    const char f = seq[2];
    if (f == 'A' || f == 'B' || f == 'C' || f == 'D' || f == 'H' || f == 'F') {
      seq[1] = 'O';
    }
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
  if (out.empty() || !bracket_paste_) {
    return out;
  }
  return std::string("\x1b[200~") + out + "\x1b[201~";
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
      sel_edge_ = SelEdge::Inside;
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
    sel_edge_ = SelEdge::Inside;
    sel_scroll_ms_ = 0;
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
    sel_px_ = x;
    sel_py_ = y;
    const int ch = cell_h();
    const int grid_h = rows_ * ch;
    int edge_y = y;
    sel_edge_ = SelEdge::Inside;
    if (y < 0) {
      sel_edge_ = SelEdge::Above;
      edge_y = 0;
    } else if (grid_h > 0 && y >= grid_h) {
      sel_edge_ = SelEdge::Below;
      edge_y = grid_h - 1;
    }
    int abs_row = 0;
    int col = 0;
    if (!cell_from_px(x, edge_y, &abs_row, &col)) {
      return false;
    }
    bool changed = extend_selection(abs_row, col);
    if (sel_edge_ != SelEdge::Inside) {
      changed = scroll_selection() || changed;
    }
    return changed;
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
