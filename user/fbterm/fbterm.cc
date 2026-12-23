// SPDX-License-Identifier: Apache-2.0
// /bin/fbterm: a text terminal on the framebuffer, /dev/fb0.
//
// Starts /sbin/getty on a pseudo terminal so the window shows a login
// prompt. What the session writes is drawn as an 80x60 grid of cells
// (8x8 glyphs, scaled 4x on a 2560x1920 surface). Keys come from
// /dev/console (USB keyboard and the serial line share that input) and
// go to the session through the pty master.
//
// AdAstra starts this when daveos.hdmi=1 (qemu_window / start_hdmi.sh).
// It can also be run by hand after insmod hdmi.ko.
//
// Escape sequences understood: the cursor moves (CUU/CUD/CUF/CUB, CUP, HVP,
// CHA), erase in display and line (ED, EL), SGR colours and inverse,
// cursor save and restore (ESC 7, ESC 8), and VT100 alternate charset
// (SO/SI and ESC ( 0 / ESC ( B) for line drawing. UTF-8 box-drawing
// characters are drawn as those same lines. Other sequences are read
// and ignored.

#include "font8x8_basic.h"

#include "fb_abi.h"
#include "lib/acs_box.h"

#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <cstdlib>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kCell = 8;
constexpr int kMaxParams = 8;

// The 16 colours of a VGA-style text screen, as 0x00RRGGBB.
constexpr uint32_t kPalette[16] = {
    0x000000, 0xcd0000, 0x00cd00, 0xcdcd00, 0x0000ee, 0xcd00cd, 0x00cdcd,
    0xe5e5e5, 0x7f7f7f, 0xff0000, 0x00ff00, 0xffff00, 0x5c5cff, 0xff00ff,
    0x00ffff, 0xffffff,
};
constexpr uint8_t kDefaultFg = 7;
constexpr uint8_t kDefaultBg = 0;

// Write |n| bytes at byte offset |off| of the framebuffer. False on error.
bool fb_write(int fd, uint64_t off, const uint8_t* buf, size_t n) {
  if (lseek(fd, static_cast<off_t>(off), SEEK_SET) < 0) {
    return false;
  }
  while (n > 0) {
    ssize_t w = write(fd, buf, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (w == 0) {
      return false;
    }
    buf += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

// Write |n| bytes to |fd| (the pty master or the console).
bool write_all(int fd, const char* buf, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, buf, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    buf += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

struct Cell {
  uint8_t ch = ' ';
  uint8_t fg = kDefaultFg;
  uint8_t bg = kDefaultBg;
  uint8_t acs = 0;
};

// The character grid, the parser for the shell's output, and the drawing of
// changed rows into the framebuffer.
class Terminal {
 public:
  Terminal(int cols, int rows, int scale, uint32_t stride, bool swap_rb)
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

  int cols() const { return cols_; }
  int rows() const { return rows_; }

  // Feeds bytes from the shell. Rows that change are marked for drawing.
  void feed(const uint8_t* p, size_t n) {
    int before = row_;
    for (size_t i = 0; i < n; i++) {
      step(p[i]);
    }
    dirty_[static_cast<size_t>(before)] = true;
    dirty_[static_cast<size_t>(row_)] = true;
  }

  // Draws every dirty row. False if the framebuffer refused a write.
  bool draw(int fb) {
    const int cell_px = kCell * scale_;
    const size_t row_bytes = static_cast<size_t>(cell_px) * stride_;
    std::vector<uint8_t> band(row_bytes, 0);
    for (int r = 0; r < rows_; r++) {
      if (!dirty_[static_cast<size_t>(r)]) {
        continue;
      }
      // The cursor can sit one past the last column after a full line; it
      // is drawn on that last column.
      int cursor_col = std::min(col_, cols_ - 1);
      for (int py = 0; py < kCell; py++) {
        uint8_t* dst = band.data() + static_cast<size_t>(py * scale_) * stride_;
        for (int c = 0; c < cols_; c++) {
          const Cell& cell = at(r, c);
          bool cursor = r == row_ && c == cursor_col;
          uint32_t fg = palette_[cell.fg & 15];
          uint32_t bg = palette_[cell.bg & 15];
          if (cursor) {
            uint32_t t = fg;
            fg = bg;
            bg = t;
          }
          uint8_t glyph = 0;
          if (cell.acs != 0 && acs_is_box(cell.ch)) {
            for (int px = 0; px < kCell; px++) {
              if (acs_pixel(cell.ch, kCell, kCell, px, py) != 0) {
                glyph = static_cast<uint8_t>(glyph | (1u << px));
              }
            }
          } else {
            uint8_t gch = cell.acs != 0 ? acs_ascii(cell.ch) : cell.ch;
            glyph = gch < 128 ? static_cast<uint8_t>(font8x8_basic[gch][py])
                              : 0;
          }
          for (int px = 0; px < kCell; px++) {
            uint32_t pix = (glyph >> px) & 1 ? fg : bg;
            size_t x0 = static_cast<size_t>(c * cell_px + px * scale_);
            for (int sx = 0; sx < scale_; sx++) {
              std::memcpy(dst + (x0 + static_cast<size_t>(sx)) * 4, &pix, 4);
            }
          }
        }
        for (int sy = 1; sy < scale_; sy++) {
          std::memcpy(dst + static_cast<size_t>(sy) * stride_, dst, stride_);
        }
      }
      uint64_t off = static_cast<uint64_t>(r * cell_px) * stride_;
      if (!fb_write(fb, off, band.data(), band.size())) {
        return false;
      }
      dirty_[static_cast<size_t>(r)] = false;
    }
    return true;
  }

  // Makes the whole screen dirty, for the first draw.
  void mark_all() {
    for (size_t r = 0; r < dirty_.size(); r++) {
      dirty_[r] = true;
    }
  }

  // Bytes the terminal owes the shell: answers to cursor-position and
  // window-size queries. Taken by the caller, which writes them to the pty.
  std::string take_reply() {
    std::string out;
    out.swap(reply_);
    return out;
  }

 private:
  enum class State { Ground, Escape, Charset, Csi, Osc, OscEsc };

  uint32_t to_fb(uint32_t rgb) const {
    if (!swap_rb_) {
      return rgb;
    }
    uint32_t r = (rgb >> 16) & 0xff;
    uint32_t b = rgb & 0xff;
    return (b << 16) | (rgb & 0x00ff00) | r;
  }

  Cell& at(int r, int c) {
    return cells_[static_cast<size_t>(r) * static_cast<size_t>(cols_) +
                  static_cast<size_t>(c)];
  }
  const Cell& at(int r, int c) const {
    return cells_[static_cast<size_t>(r) * static_cast<size_t>(cols_) +
                  static_cast<size_t>(c)];
  }

  void touch(int r) { dirty_[static_cast<size_t>(r)] = true; }

  void step(uint8_t c) {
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

  void ground(uint8_t c) {
    switch (c) {
      case 0x1b:
        utf8_left_ = 0;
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
    if (c >= 0x80) {
      utf8_byte(c);
      return;
    }
    utf8_left_ = 0;
    if (c >= 0x20 && c < 0x7f) {
      put(c);
    }
  }

  void utf8_byte(uint8_t c) {
    if (utf8_left_ > 0 && (c & 0xc0) == 0x80) {
      utf8_cp_ = (utf8_cp_ << 6) | (c & 0x3fu);
      utf8_left_--;
      if (utf8_left_ == 0) {
        uint8_t acs = utf8_box_acs(utf8_cp_);
        if (acs != 0) {
          bool saved = acs_;
          acs_ = true;
          put(acs);
          acs_ = saved;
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

  void escape(uint8_t c) {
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
    if (c == '7') {
      saved_row_ = row_;
      saved_col_ = col_;
    } else if (c == '8') {
      row_ = saved_row_;
      col_ = saved_col_;
    }
  }

  void csi_byte(uint8_t c) {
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
      // A sequence with no parameters (ESC [ m) has none pushed.
      if (param_ >= 0 || nparams_ > 0) {
        push_param();
      }
      state_ = State::Ground;
      // DEC private modes (cursor visibility and the like) are not kept.
      if (!private_) {
        csi(c);
      }
      return;
    }
    // Intermediate bytes and anything else: keep reading the sequence.
  }

  void push_param() {
    if (nparams_ < kMaxParams) {
      params_[nparams_++] = param_;
    }
    param_ = -1;
  }

  // Parameter |i|, or |def| when it is missing or zero (for counts and
  // positions, zero means the default).
  int param(int i, int def) const {
    if (i >= nparams_ || params_[i] <= 0) {
      return def;
    }
    return params_[i];
  }

  void csi(uint8_t final) {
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
        // ESC [ 6 n: where the cursor is, as ESC [ row ; col R.
        if (param(0, 0) == 6) {
          reply_ += "\x1b[" + std::to_string(row_ + 1) + ";" +
                    std::to_string(col_ + 1) + "R";
        }
        return;
      case 't':
        // ESC [ 18 t: the text area in characters, as ESC [ 8 ; rows ; cols t.
        if (param(0, 0) == 18) {
          reply_ += "\x1b[8;" + std::to_string(rows_) + ";" +
                    std::to_string(cols_) + "t";
        }
        return;
      default:
        return;
    }
  }

  void erase_span(int r, int from, int to) {
    for (int c = std::max(0, from); c < std::min(cols_, to); c++) {
      at(r, c) = Cell{' ', kDefaultFg, bg_};
    }
    touch(r);
  }

  void erase_line(int mode) {
    if (mode == 0) {
      erase_span(row_, col_, cols_);
    } else if (mode == 1) {
      erase_span(row_, 0, col_ + 1);
    } else {
      erase_span(row_, 0, cols_);
    }
  }

  void erase_display(int mode) {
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

  void sgr() {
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
      // Bold, underline and the rest are read and ignored.
    }
  }

  void reset_attributes() {
    fg_ = kDefaultFg;
    bg_ = kDefaultBg;
    inverse_ = false;
  }

  void put(uint8_t c) {
    if (col_ >= cols_) {
      col_ = 0;
      newline();
    }
    uint8_t fg = inverse_ ? bg_ : fg_;
    uint8_t bg = inverse_ ? fg_ : bg_;
    at(row_, col_) =
        Cell{c, fg, bg, static_cast<uint8_t>((acs_ || g0_acs_) ? 1 : 0)};
    touch(row_);
    col_++;
  }

  void newline() {
    if (row_ == rows_ - 1) {
      scroll();
    } else {
      row_++;
    }
  }

  void scroll() {
    size_t row_bytes = static_cast<size_t>(cols_);
    for (int r = 1; r < rows_; r++) {
      std::memmove(&cells_[static_cast<size_t>(r - 1) * row_bytes],
                   &cells_[static_cast<size_t>(r) * row_bytes],
                   row_bytes * sizeof(Cell));
    }
    erase_span(rows_ - 1, 0, cols_);
    mark_all();
  }

  int cols_;
  int rows_;
  int scale_;
  uint32_t stride_;
  std::vector<Cell> cells_;
  std::vector<bool> dirty_;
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
  bool acs_ = false;
  bool g0_acs_ = false;
  uint32_t utf8_cp_ = 0;
  int utf8_left_ = 0;

  State state_ = State::Ground;
  int params_[kMaxParams] = {};
  int nparams_ = 0;
  int param_ = -1;
  bool private_ = false;
};

// Puts |fd| in raw mode and restores it when destroyed.
class RawTty {
 public:
  explicit RawTty(int fd) : fd_(fd) {}
  bool enter() {
    if (fd_ < 0 || tcgetattr(fd_, &saved_) != 0) {
      return false;
    }
    termios raw = saved_;
    cfmakeraw(&raw);
    if (tcsetattr(fd_, TCSANOW, &raw) != 0) {
      return false;
    }
    active_ = true;
    return true;
  }
  ~RawTty() { leave(); }
  void leave() {
    if (active_) {
      (void)tcsetattr(fd_, TCSANOW, &saved_);
      active_ = false;
    }
  }

 private:
  int fd_ = -1;
  termios saved_{};
  bool active_ = false;
};

// Opens the pty pair and starts /sbin/getty on the slave. Getty loops login
// sessions. Returns the master, or -1 with |why| set.
int start_getty(int cols, int rows, pid_t* child, const char** why) {
  int master = posix_openpt(O_RDWR | O_NOCTTY);
  char slave_name[32];
  if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
      ptsname_r(master, slave_name, sizeof(slave_name)) != 0) {
    *why = "pty setup failed";
    return -1;
  }
  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(cols);
  ws.ws_row = static_cast<unsigned short>(rows);
  (void)ioctl(master, TIOCSWINSZ, &ws);

  /* Leave the pty cooked. login and the shell set their own read mode, and
   * ssh copies the mode it finds when a command starts. Opening the slave
   * here would mark the pair hung-up, so the master would read EOF before
   * getty attaches. */

  pid_t pid = fork();
  if (pid < 0) {
    close(master);
    *why = "fork failed";
    return -1;
  }
  if (pid == 0) {
    close(master);
    setenv("TERM", "ansi", 1);
    char* argv[] = {const_cast<char*>("/sbin/getty"), slave_name, nullptr};
    execv(argv[0], argv);
    _exit(127);
  }
  *child = pid;
  return master;
}

}  // namespace

int main() {
  int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
  if (fb < 0) {
    static const char msg[] = "fbterm: /dev/fb0: no framebuffer (insmod hdmi.ko)\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    return 1;
  }
  DaveosFbInfo info{};
  if (ioctl(fb, DAVEOS_FBIOGET_INFO, &info) != 0) {
    static const char msg[] = "fbterm: cannot read the framebuffer geometry\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    return 1;
  }
  // Grow the default 640x480 QEMU window to 2560x1920 so 4x-scaled text
  // still fits 80x60 and the cocoa window opens at a usable size.
  if (info.width < 2560 || info.height < 1920) {
    DaveosFbMode want{};
    want.width = 2560;
    want.height = 1920;
    want.format = DAVEOS_FB_XRGB8888;
    want.port = info.port;
    if (ioctl(fb, DAVEOS_FBIOSET_MODE, &want) == 0) {
      (void)ioctl(fb, DAVEOS_FBIOGET_INFO, &info);
    }
  }
  if (info.bpp != 32 || (info.format != DAVEOS_FB_XRGB8888 &&
                         info.format != DAVEOS_FB_XBGR8888)) {
    static const char msg[] = "fbterm: needs a 32-bit XRGB or XBGR framebuffer\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    return 1;
  }
  bool swap_rb = info.format == DAVEOS_FB_XBGR8888;
  int scale = 1;
  if (info.width >= 2560 && info.height >= 1920) {
    scale = 4;
  } else if (info.width >= 1280 && info.height >= 960) {
    scale = 2;
  }
  int cell_px = kCell * scale;

  int cols = static_cast<int>(info.width) / cell_px;
  int rows = static_cast<int>(info.height) / cell_px;
  if (cols < 1 || rows < 1) {
    return 1;
  }

  // Keyboard: the same console the USB HID path and the serial line feed.
  // Open it ourselves so AdAstra can launch us with stdin closed.
  int kbd = open("/dev/console", O_RDONLY | O_CLOEXEC);
  if (kbd < 0) {
    kbd = STDIN_FILENO;
  }
  RawTty raw_kbd(kbd);
  if (!raw_kbd.enter()) {
    static const char msg[] = "fbterm: cannot put the console in raw mode\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    return 1;
  }

  // Blank the whole surface, including the strip beyond the last full cell.
  DaveosFbFill clear{};
  clear.x = 0;
  clear.y = 0;
  clear.width = static_cast<int32_t>(info.width);
  clear.height = static_cast<int32_t>(info.height);
  clear.color = 0;
  (void)ioctl(fb, DAVEOS_FBIOFILL, &clear);

  pid_t session = 0;
  const char* why = nullptr;
  int master = start_getty(cols, rows, &session, &why);
  if (master < 0) {
    raw_kbd.leave();
    static char msg[64];
    int n = snprintf(msg, sizeof(msg), "fbterm: %s\n", why);
    (void)write(STDERR_FILENO, msg, static_cast<size_t>(n));
    return 1;
  }

  Terminal term(cols, rows, scale, info.stride, swap_rb);
  term.mark_all();
  (void)term.draw(fb);

  uint8_t buf[1024];
  for (;;) {
    pollfd fds[2] = {{kbd, POLLIN, 0}, {master, POLLIN, 0}};
    if (poll(fds, 2, -1) < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (fds[0].revents != 0) {
      ssize_t n = read(kbd, buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) {
          continue;
        }
        break;
      }
      if (n == 0) {
        break;
      }
      if (!write_all(master, reinterpret_cast<const char*>(buf),
                     static_cast<size_t>(n))) {
        break;
      }
    }
    if (fds[1].revents != 0) {
      ssize_t n = read(master, buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) {
          continue;
        }
        break;
      }
      if (n == 0) {
        // Getty closed its end of the pty.
        break;
      }
      term.feed(buf, static_cast<size_t>(n));
      std::string reply = term.take_reply();
      if (!reply.empty() &&
          !write_all(master, reply.data(), reply.size())) {
        break;
      }
      if (!term.draw(fb)) {
        break;
      }
    }
  }

  close(master);
  int status = 0;
  (void)waitpid(session, &status, 0);
  raw_kbd.leave();
  if (kbd != STDIN_FILENO) {
    close(kbd);
  }
  return 0;
}
