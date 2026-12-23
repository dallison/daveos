/* Curio paints a cell grid and speaks VT100. The C wrappers are the curses
 * and panel calls. No ncurses source is used. */
#include "curses.h"
#include "panel.h"

struct screen {
  int unused;
};

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <new>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace curio {

constexpr int kPairs = 64;
constexpr int kUnget = 16;

struct Panel {
  WINDOW* win;
  Panel* above;
  Panel* below;
  int hidden;
};

class Term {
 public:
  int open_tty();
  int close_tty();
  int apply();
  int read_key(WINDOW* win);
  void paint();
  void place_cursor(WINDOW* win);
  void beep();

  bool have = false;
  bool ended = false;
  bool echo_on = false;
  bool colors = false;
  termios orig{};
  termios prog{};
  termios saved{};
  bool have_saved = false;
  short pairs[kPairs][2]{};
  int unget[kUnget]{};
  int unget_n = 0;
  int cursor_vis = 1;
  int need_clear = 0;
  /* True after paint() has written to the terminal. endwin uses this so a
   * program that opens curses and exits before drawing does not move the
   * cursor. */
  bool drew = false;
  WINDOW* focus = nullptr;
  Panel* top = nullptr;
  Panel* bottom = nullptr;
};

Term g_term;

static bool live() { return stdscr != nullptr; }

static chtype* at(WINDOW* win, int y, int x) {
  return &win->_cells[y * win->_stride + x];
}

static void mark_dirty(WINDOW* win, int y) {
  if (win == nullptr || y < 0 || y >= win->_maxy) {
    return;
  }
  if (win->_dirty != nullptr) {
    win->_dirty[y] = 1;
  }
  if (win->_parent != nullptr) {
    mark_dirty(win->_parent, y + win->_pary);
  }
}

int clear_eol(WINDOW* win);
void free_win(WINDOW* win);

static chtype styled(WINDOW* win, chtype ch) {
  chtype attrs = win->_attrs;
  if ((ch & A_COLOR) != 0) {
    attrs = (attrs & ~A_COLOR) | (ch & A_COLOR);
  }
  attrs |= ch & (A_ATTRIBUTES & ~A_COLOR);
  chtype glyph = ch & (A_CHARTEXT | A_ALTCHARSET);
  if ((glyph & A_CHARTEXT) == 0) {
    glyph |= win->_bkgd & A_CHARTEXT;
  }
  return glyph | (attrs & ~A_ALTCHARSET) | (glyph & A_ALTCHARSET);
}

static void put_at(WINDOW* win, int y, int x, chtype ch) {
  chtype* cell = at(win, y, x);
  chtype next = styled(win, ch);
  if (*cell == next) {
    return;
  }
  *cell = next;
  mark_dirty(win, y);
}

static int scroll_up(WINDOW* win, int n) {
  if (win == nullptr || win->_owns == 0 || n <= 0 || win->_maxy <= 0) {
    return ERR;
  }
  if (n > win->_maxy) {
    n = win->_maxy;
  }
  int keep = win->_maxy - n;
  if (keep > 0) {
    memmove(win->_cells, win->_cells + n * win->_stride,
            static_cast<size_t>(keep) * static_cast<size_t>(win->_stride) *
                sizeof(chtype));
  }
  chtype blank = styled(win, ' ');
  for (int y = keep; y < win->_maxy; y++) {
    for (int x = 0; x < win->_maxx; x++) {
      *at(win, y, x) = blank;
    }
    mark_dirty(win, y);
  }
  for (int y = 0; y < keep; y++) {
    mark_dirty(win, y);
  }
  return OK;
}

static int advance(WINDOW* win) {
  win->_curx++;
  if (win->_curx < win->_maxx) {
    return OK;
  }
  win->_curx = 0;
  if (win->_cury + 1 < win->_maxy) {
    win->_cury++;
    return OK;
  }
  if (win->_scroll) {
    scroll_up(win, 1);
    win->_cury = static_cast<short>(win->_maxy - 1);
    return OK;
  }
  win->_curx = static_cast<short>(win->_maxx - 1);
  return ERR;
}

int add_ch(WINDOW* win, chtype ch) {
  if (!live() || win == nullptr) {
    return ERR;
  }
  unsigned char c = static_cast<unsigned char>(ch & A_CHARTEXT);
  if ((ch & A_ALTCHARSET) == 0 && c == '\n') {
    clear_eol(win);
    win->_curx = 0;
    if (win->_cury + 1 < win->_maxy) {
      win->_cury++;
      return OK;
    }
    if (win->_scroll) {
      scroll_up(win, 1);
      return OK;
    }
    return ERR;
  }
  if ((ch & A_ALTCHARSET) == 0 && c == '\r') {
    win->_curx = 0;
    return OK;
  }
  if ((ch & A_ALTCHARSET) == 0 && (c == '\b' || c == 127)) {
    if (win->_curx > 0) {
      win->_curx--;
    }
    return OK;
  }
  if ((ch & A_ALTCHARSET) == 0 && c == '\t') {
    int stop = TABSIZE > 0 ? TABSIZE : 8;
    int next = ((win->_curx / stop) + 1) * stop;
    if (next > win->_maxx) {
      next = win->_maxx;
    }
    while (win->_curx < next) {
      put_at(win, win->_cury, win->_curx, ' ');
      if (advance(win) == ERR) {
        return ERR;
      }
    }
    return OK;
  }
  if (win->_cury < 0 || win->_curx < 0 || win->_cury >= win->_maxy ||
      win->_curx >= win->_maxx) {
    return ERR;
  }
  put_at(win, win->_cury, win->_curx, ch);
  int st = advance(win);
  if (win->_immed) {
    wrefresh(win);
  }
  return st;
}

int move_to(WINDOW* win, int y, int x) {
  if (win == nullptr || y < 0 || x < 0 || y >= win->_maxy || x >= win->_maxx) {
    return ERR;
  }
  win->_cury = static_cast<short>(y);
  win->_curx = static_cast<short>(x);
  return OK;
}

int add_nstr(WINDOW* win, const char* s, int n) {
  if (win == nullptr || s == nullptr) {
    return ERR;
  }
  for (int i = 0; s[i] != '\0' && (n < 0 || i < n); i++) {
    if (add_ch(win, static_cast<unsigned char>(s[i])) == ERR) {
      return ERR;
    }
  }
  return OK;
}

int clear_eol(WINDOW* win) {
  if (win == nullptr) {
    return ERR;
  }
  chtype blank = styled(win, ' ');
  for (int x = win->_curx; x < win->_maxx; x++) {
    *at(win, win->_cury, x) = blank;
  }
  mark_dirty(win, win->_cury);
  return OK;
}

int clear_bot(WINDOW* win) {
  if (win == nullptr) {
    return ERR;
  }
  clear_eol(win);
  chtype blank = styled(win, ' ');
  for (int y = win->_cury + 1; y < win->_maxy; y++) {
    for (int x = 0; x < win->_maxx; x++) {
      *at(win, y, x) = blank;
    }
    mark_dirty(win, y);
  }
  return OK;
}

int erase_win(WINDOW* win) {
  if (win == nullptr) {
    return ERR;
  }
  chtype blank = styled(win, ' ');
  for (int y = 0; y < win->_maxy; y++) {
    for (int x = 0; x < win->_maxx; x++) {
      *at(win, y, x) = blank;
    }
    mark_dirty(win, y);
  }
  win->_cury = 0;
  win->_curx = 0;
  return OK;
}

int clear_win(WINDOW* win) {
  if (erase_win(win) == ERR) {
    return ERR;
  }
  win->_clear = 1;
  return OK;
}

int attr_on(WINDOW* win, attr_t attrs) {
  if (win == nullptr) {
    return ERR;
  }
  win->_attrs |= attrs;
  return OK;
}

int attr_off(WINDOW* win, attr_t attrs) {
  if (win == nullptr) {
    return ERR;
  }
  win->_attrs &= ~attrs;
  return OK;
}

int attr_set(WINDOW* win, attr_t attrs) {
  if (win == nullptr) {
    return ERR;
  }
  win->_attrs = attrs;
  return OK;
}

int set_color(WINDOW* win, short pair, void* opts) {
  (void)opts;
  if (win == nullptr || pair < 0 || pair >= kPairs) {
    return ERR;
  }
  win->_attrs = (win->_attrs & ~A_COLOR) | COLOR_PAIR(pair);
  return OK;
}

static WINDOW* alloc_win(int nlines, int ncols, int begy, int begx, int owns) {
  if (nlines <= 0 || ncols <= 0) {
    return nullptr;
  }
  WINDOW* win = new (std::nothrow) WINDOW();
  if (win == nullptr) {
    return nullptr;
  }
  memset(win, 0, sizeof(*win));
  win->_maxy = static_cast<short>(nlines);
  win->_maxx = static_cast<short>(ncols);
  win->_begy = static_cast<short>(begy);
  win->_begx = static_cast<short>(begx);
  win->_attrs = A_NORMAL;
  win->_bkgd = ' ';
  win->_delay = -1;
  win->_owns = static_cast<unsigned char>(owns);
  win->_stride = ncols;
  if (owns) {
    size_t n = static_cast<size_t>(nlines) * static_cast<size_t>(ncols);
    win->_cells = new (std::nothrow) chtype[n];
    win->_dirty = new (std::nothrow) unsigned char[static_cast<size_t>(nlines)];
    if (win->_cells == nullptr || win->_dirty == nullptr) {
      delete[] win->_cells;
      delete[] win->_dirty;
      delete win;
      return nullptr;
    }
    for (size_t i = 0; i < n; i++) {
      win->_cells[i] = ' ';
    }
    memset(win->_dirty, 1, static_cast<size_t>(nlines));
  }
  return win;
}

static WINDOW* make_sub(WINDOW* orig, int nlines, int ncols, int py, int px,
                        int begy, int begx) {
  if (orig == nullptr || py < 0 || px < 0) {
    return nullptr;
  }
  if (nlines == 0) {
    nlines = orig->_maxy - py;
  }
  if (ncols == 0) {
    ncols = orig->_maxx - px;
  }
  if (nlines <= 0 || ncols <= 0 || py + nlines > orig->_maxy ||
      px + ncols > orig->_maxx) {
    return nullptr;
  }
  WINDOW* win = alloc_win(nlines, ncols, begy, begx, 0);
  if (win == nullptr) {
    return nullptr;
  }
  win->_parent = orig;
  win->_sub = 1;
  win->_pary = static_cast<short>(py);
  win->_parx = static_cast<short>(px);
  win->_stride = orig->_stride;
  win->_cells = orig->_cells + py * orig->_stride + px;
  win->_dirty = new (std::nothrow) unsigned char[static_cast<size_t>(nlines)];
  if (win->_dirty == nullptr) {
    delete win;
    return nullptr;
  }
  memset(win->_dirty, 1, static_cast<size_t>(nlines));
  win->_attrs = orig->_attrs;
  win->_bkgd = orig->_bkgd;
  return win;
}

int draw_border(WINDOW* win, chtype ls, chtype rs, chtype ts, chtype bs, chtype tl,
            chtype tr, chtype bl, chtype br) {
  if (win == nullptr || win->_maxy <= 0 || win->_maxx <= 0) {
    return ERR;
  }
  if (ls == 0) {
    ls = ACS_VLINE;
  }
  if (rs == 0) {
    rs = ACS_VLINE;
  }
  if (ts == 0) {
    ts = ACS_HLINE;
  }
  if (bs == 0) {
    bs = ACS_HLINE;
  }
  if (tl == 0) {
    tl = ACS_ULCORNER;
  }
  if (tr == 0) {
    tr = ACS_URCORNER;
  }
  if (bl == 0) {
    bl = ACS_LLCORNER;
  }
  if (br == 0) {
    br = ACS_LRCORNER;
  }
  int y0 = 0;
  int x0 = 0;
  int y1 = win->_maxy - 1;
  int x1 = win->_maxx - 1;
  if (win->_maxy == 1) {
    for (int x = 0; x < win->_maxx; x++) {
      put_at(win, 0, x, ts);
    }
    return OK;
  }
  if (win->_maxx == 1) {
    for (int y = 0; y < win->_maxy; y++) {
      put_at(win, y, 0, ls);
    }
    return OK;
  }
  put_at(win, y0, x0, tl);
  put_at(win, y0, x1, tr);
  put_at(win, y1, x0, bl);
  put_at(win, y1, x1, br);
  for (int x = 1; x < x1; x++) {
    put_at(win, y0, x, ts);
    put_at(win, y1, x, bs);
  }
  for (int y = 1; y < y1; y++) {
    put_at(win, y, x0, ls);
    put_at(win, y, x1, rs);
  }
  return OK;
}

int draw_hline(WINDOW* win, chtype ch, int n) {
  if (win == nullptr || n <= 0) {
    return ERR;
  }
  if (ch == 0) {
    ch = ACS_HLINE;
  }
  int x = win->_curx;
  while (n > 0 && x < win->_maxx) {
    put_at(win, win->_cury, x, ch);
    x++;
    n--;
  }
  return OK;
}

int draw_vline(WINDOW* win, chtype ch, int n) {
  if (win == nullptr || n <= 0) {
    return ERR;
  }
  if (ch == 0) {
    ch = ACS_VLINE;
  }
  int y = win->_cury;
  while (n > 0 && y < win->_maxy) {
    put_at(win, y, win->_curx, ch);
    y++;
    n--;
  }
  return OK;
}

int scroll_lines(WINDOW* win, int n) {
  if (win == nullptr || !win->_scroll || win->_owns == 0) {
    return ERR;
  }
  if (n == 0) {
    return OK;
  }
  if (n > 0) {
    return scroll_up(win, n);
  }
  n = -n;
  if (n > win->_maxy) {
    n = win->_maxy;
  }
  int keep = win->_maxy - n;
  if (keep > 0) {
    memmove(win->_cells + n * win->_stride, win->_cells,
            static_cast<size_t>(keep) * static_cast<size_t>(win->_stride) *
                sizeof(chtype));
  }
  chtype blank = styled(win, ' ');
  for (int y = 0; y < n; y++) {
    for (int x = 0; x < win->_maxx; x++) {
      *at(win, y, x) = blank;
    }
  }
  for (int y = 0; y < win->_maxy; y++) {
    mark_dirty(win, y);
  }
  return OK;
}

int insert_ch(WINDOW* win, chtype ch) {
  if (win == nullptr || win->_cury < 0 || win->_curx < 0 ||
      win->_cury >= win->_maxy || win->_curx >= win->_maxx) {
    return ERR;
  }
  for (int x = win->_maxx - 1; x > win->_curx; x--) {
    *at(win, win->_cury, x) = *at(win, win->_cury, x - 1);
  }
  put_at(win, win->_cury, win->_curx, ch);
  return OK;
}

int delete_ch(WINDOW* win) {
  if (win == nullptr || win->_cury < 0 || win->_curx < 0 ||
      win->_cury >= win->_maxy || win->_curx >= win->_maxx) {
    return ERR;
  }
  for (int x = win->_curx; x < win->_maxx - 1; x++) {
    *at(win, win->_cury, x) = *at(win, win->_cury, x + 1);
  }
  *at(win, win->_cury, win->_maxx - 1) = styled(win, ' ');
  mark_dirty(win, win->_cury);
  return OK;
}

int insert_lines(WINDOW* win, int n) {
  if (win == nullptr || win->_owns == 0) {
    return ERR;
  }
  if (n == 0) {
    return OK;
  }
  int y = win->_cury;
  if (y < 0 || y >= win->_maxy) {
    return ERR;
  }
  if (n > 0) {
    int count = n;
    if (y + count > win->_maxy) {
      count = win->_maxy - y;
    }
    int keep = win->_maxy - y - count;
    if (keep > 0) {
      memmove(at(win, y + count, 0), at(win, y, 0),
              static_cast<size_t>(keep) * static_cast<size_t>(win->_stride) *
                  sizeof(chtype));
    }
    chtype blank = styled(win, ' ');
    for (int row = y; row < y + count; row++) {
      for (int x = 0; x < win->_maxx; x++) {
        *at(win, row, x) = blank;
      }
    }
  } else {
    int count = -n;
    if (y + count > win->_maxy) {
      count = win->_maxy - y;
    }
    int keep = win->_maxy - y - count;
    if (keep > 0) {
      memmove(at(win, y, 0), at(win, y + count, 0),
              static_cast<size_t>(keep) * static_cast<size_t>(win->_stride) *
                  sizeof(chtype));
    }
    chtype blank = styled(win, ' ');
    for (int row = win->_maxy - count; row < win->_maxy; row++) {
      for (int x = 0; x < win->_maxx; x++) {
        *at(win, row, x) = blank;
      }
    }
  }
  for (int row = y; row < win->_maxy; row++) {
    mark_dirty(win, row);
  }
  return OK;
}

int read_nstr(WINDOW* win, char* s, int n) {
  if (win == nullptr || s == nullptr || n <= 0) {
    return ERR;
  }
  int got = 0;
  int y = win->_cury;
  int x = win->_curx;
  while (got < n - 1 && y < win->_maxy) {
    while (got < n - 1 && x < win->_maxx) {
      unsigned char c = static_cast<unsigned char>(*at(win, y, x) & A_CHARTEXT);
      s[got++] = c == 0 ? ' ' : static_cast<char>(c);
      x++;
    }
    y++;
    x = 0;
  }
  s[got] = '\0';
  return got;
}

static void copy_overlap(const WINDOW* src, WINDOW* dst, int blanks) {
  for (int y = 0; y < src->_maxy; y++) {
    int sy = src->_begy + y;
    int dy = sy - dst->_begy;
    if (dy < 0 || dy >= dst->_maxy) {
      continue;
    }
    for (int x = 0; x < src->_maxx; x++) {
      int sx = src->_begx + x;
      int dx = sx - dst->_begx;
      if (dx < 0 || dx >= dst->_maxx) {
        continue;
      }
      chtype ch = src->_cells[y * src->_stride + x];
      if (!blanks && (ch & A_CHARTEXT) == ' ') {
        continue;
      }
      dst->_cells[dy * dst->_stride + dx] = ch;
      mark_dirty(dst, dy);
    }
  }
}

static bool acs_box(unsigned char c) {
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

static char acs_glyph(unsigned char c) {
  switch (c) {
    case 'q':
    case 'o':
    case 's':
      return '-';
    case 'x':
      return '|';
    case 'l':
    case 'm':
    case 'k':
    case 'j':
    case 't':
    case 'u':
    case 'w':
    case 'v':
    case 'n':
    case '`':
      return '+';
    case 'a':
    case 'h':
    case '0':
      return '#';
    case 'f':
    case 'g':
      return '+';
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

class Out {
 public:
  void put(char c) {
    if (n_ == sizeof(buf_)) {
      flush();
    }
    buf_[n_++] = c;
  }
  void write(const char* s) {
    while (*s != '\0') {
      put(*s++);
    }
  }
  void flush() {
    int off = 0;
    while (off < n_) {
      ssize_t w = ::write(STDOUT_FILENO, buf_ + off, static_cast<size_t>(n_ - off));
      if (w < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (w == 0) {
        break;
      }
      off += static_cast<int>(w);
    }
    if (off < n_) {
      int left = n_ - off;
      for (int i = 0; i < left; i++) {
        buf_[i] = buf_[off + i];
      }
      n_ = left;
      return;
    }
    n_ = 0;
  }

 private:
  // Keep this small: fido draws from co20 coroutines with modest stacks.
  char buf_[1024];
  int n_ = 0;
};

static int term_y = -1;
static int term_x = -1;
static int term_fg = -2;
static int term_bg = -2;
static int term_bold = -1;
static int term_rev = -1;
static int term_acs = 0;

/* xterm, screen, and tmux select DEC graphics with ESC ( 0. VT100 and the
 * DaveOS ansi console use SO/SI, which only works when G1 is already graphics. */
static bool term_xterm_acs() {
  const char* term = getenv("TERM");
  if (term == nullptr || term[0] == '\0') {
    return false;
  }
  return strncmp(term, "xterm", 5) == 0 || strncmp(term, "screen", 6) == 0 ||
         strncmp(term, "tmux", 4) == 0;
}

static const char* acs_on_seq() { return term_xterm_acs() ? "\033(0" : "\016"; }

static const char* acs_off_seq() { return term_xterm_acs() ? "\033(B" : "\017"; }

/* Host xterm-256color sessions, including macOS Terminal, draw Unicode box
 * characters and leave DEC graphics as the ACS letter. */
static const char* utf8_box(unsigned char c) {
  switch (c) {
    case 'q':
      return "\xe2\x94\x80";
    case 'x':
      return "\xe2\x94\x82";
    case 'l':
      return "\xe2\x94\x8c";
    case 'k':
      return "\xe2\x94\x90";
    case 'm':
      return "\xe2\x94\x94";
    case 'j':
      return "\xe2\x94\x98";
    case 't':
      return "\xe2\x94\x9c";
    case 'u':
      return "\xe2\x94\xa4";
    case 'w':
      return "\xe2\x94\xac";
    case 'v':
      return "\xe2\x94\xb4";
    case 'n':
      return "\xe2\x94\xbc";
    default:
      return "?";
  }
}

static void set_acs(Out* out, int on) {
  if (term_acs == on) {
    return;
  }
  out->write(on ? acs_on_seq() : acs_off_seq());
  term_acs = on;
}

static void cup(Out* out, int y, int x) {
  char seq[32];
  snprintf(seq, sizeof(seq), "\033[%d;%dH", y + 1, x + 1);
  out->write(seq);
  term_y = y;
  term_x = x;
}

static void sgr(Out* out, chtype ch) {
  int rev = (ch & (A_REVERSE | A_STANDOUT)) != 0;
  int bold = (ch & A_BOLD) != 0;
  short fg = g_term.pairs[PAIR_NUMBER(ch) < kPairs ? PAIR_NUMBER(ch) : 0][0];
  short bg = g_term.pairs[PAIR_NUMBER(ch) < kPairs ? PAIR_NUMBER(ch) : 0][1];
  if (rev) {
    short tmp = fg;
    fg = bg;
    bg = tmp;
  }
  if (fg == term_fg && bg == term_bg && bold == term_bold && rev == term_rev) {
    return;
  }
  term_fg = fg;
  term_bg = bg;
  term_bold = bold;
  term_rev = rev;
  char seq[48];
  int fg_code = fg < 0 ? 39 : (bold && fg < 8 ? 90 + fg : 30 + fg);
  int bg_code = bg < 0 ? 49 : 40 + (bg < 8 ? bg : 7);
  snprintf(seq, sizeof(seq), "\033[0;%d;%dm", fg_code, bg_code);
  out->write(seq);
}

static void paint_cell(Out* out, int y, int x, chtype ch) {
  if (term_y != y || term_x != x) {
    cup(out, y, x);
  }
  sgr(out, ch);
  char glyph = ' ';
  int acs = 0;
  if ((ch & A_INVIS) == 0) {
    unsigned char c = static_cast<unsigned char>(ch & A_CHARTEXT);
    if ((ch & A_ALTCHARSET) != 0 && acs_box(c)) {
      glyph = static_cast<char>(c);
      acs = 1;
    } else if ((ch & A_ALTCHARSET) != 0) {
      glyph = acs_glyph(c);
    } else {
      glyph = c < 32 ? ' ' : static_cast<char>(c);
    }
  }
  if (acs != 0 && term_xterm_acs()) {
    set_acs(out, 0);
    out->write(utf8_box(static_cast<unsigned char>(glyph)));
  } else {
    set_acs(out, acs);
    out->put(glyph);
  }
  term_x = x + 1;
}

/* A space with no color or video attributes. ED2 and EL leave that cell
 * only when the erase uses the terminal default background. */
static bool plain_blank(chtype ch) {
  return ch == static_cast<chtype>(' ');
}

static short pair0_bg() { return g_term.pairs[0][1]; }

static void forget_screen() {
  if (curscr == nullptr || curscr->_cells == nullptr || LINES <= 0 || COLS <= 0) {
    return;
  }
  size_t n = static_cast<size_t>(LINES) * static_cast<size_t>(COLS);
  for (size_t i = 0; i < n; i++) {
    curscr->_cells[i] = 0;
  }
}

static bool tail_plain_blank(int y, int x) {
  for (int c = x; c < COLS; c++) {
    if (!plain_blank(newscr->_cells[y * COLS + c])) {
      return false;
    }
  }
  return true;
}

void Term::paint() {
  if (newscr == nullptr || curscr == nullptr) {
    return;
  }
  drew = true;
  Out out;
  if (need_clear) {
    /* ED2 does not home the cursor. Paint pair 0 first so a BCE terminal
     * erases to the curses background (black unless default colors are on).
     * Then forget curscr so every cell is redrawn on terminals that clear
     * to the host default instead. */
    out.write(acs_off_seq());
    term_acs = 0;
    term_fg = -2;
    term_bg = -2;
    term_bold = -1;
    term_rev = -1;
    sgr(&out, static_cast<chtype>(' '));
    out.write("\033[2J\033[H");
    term_y = 0;
    term_x = 0;
    need_clear = 0;
    forget_screen();
    for (int y = 0; y < LINES; y++) {
      newscr->_dirty[y] = 1;
    }
  }
  for (int y = 0; y < LINES; y++) {
    if (newscr->_dirty[y] == 0) {
      continue;
    }
    for (int x = 0; x < COLS; x++) {
      chtype ch = newscr->_cells[y * COLS + x];
      if (ch == curscr->_cells[y * COLS + x]) {
        continue;
      }
      /* EL erases to the current background on BCE terminals and to the
       * host default otherwise. Use it only when pair 0 wants that default. */
      if (plain_blank(ch) && tail_plain_blank(y, x) && pair0_bg() < 0) {
        if (term_y != y || term_x != x) {
          cup(&out, y, x);
        }
        sgr(&out, ch);
        set_acs(&out, 0);
        out.write("\033[K");
        for (int c = x; c < COLS; c++) {
          curscr->_cells[y * COLS + c] = static_cast<chtype>(' ');
        }
        term_x = COLS;
        break;
      }
      paint_cell(&out, y, x, ch);
      curscr->_cells[y * COLS + x] = ch;
    }
    newscr->_dirty[y] = 0;
  }
  set_acs(&out, 0);
  /* place_cursor writes its own CUP. Flush first so that sequence cannot
   * land in the middle of a CSI that filled the 1024-byte paint buffer. */
  out.flush();
  if (focus != nullptr && focus->_leaveok == 0) {
    place_cursor(focus);
  }
}

void Term::place_cursor(WINDOW* win) {
  if (win == nullptr) {
    return;
  }
  Out out;
  int y = win->_begy + win->_cury;
  int x = win->_begx + win->_curx;
  if (y < 0) {
    y = 0;
  }
  if (x < 0) {
    x = 0;
  }
  if (y >= LINES) {
    y = LINES - 1;
  }
  if (x >= COLS) {
    x = COLS - 1;
  }
  cup(&out, y, x);
  out.flush();
}

void Term::beep() {
  char c = '\a';
  (void)::write(STDOUT_FILENO, &c, 1);
}

int copy_to_screen(WINDOW* win) {
  if (!live() || win == nullptr || newscr == nullptr) {
    return ERR;
  }
  if (win->_clear) {
    chtype blank = ' ';
    for (int i = 0; i < LINES * COLS; i++) {
      newscr->_cells[i] = blank;
    }
    memset(newscr->_dirty, 1, static_cast<size_t>(LINES));
    g_term.need_clear = 1;
    win->_clear = 0;
    touchwin(win);
  }
  for (int y = 0; y < win->_maxy; y++) {
    if (win->_dirty != nullptr && win->_dirty[y] == 0) {
      continue;
    }
    for (int x = 0; x < win->_maxx; x++) {
      int sy = win->_begy + y;
      int sx = win->_begx + x;
      if (sy < 0 || sx < 0 || sy >= LINES || sx >= COLS) {
        continue;
      }
      newscr->_cells[sy * COLS + sx] = *at(win, y, x);
      newscr->_dirty[sy] = 1;
    }
    if (win->_dirty != nullptr) {
      win->_dirty[y] = 0;
    }
  }
  if (win->_leaveok == 0) {
    g_term.focus = win;
  }
  return OK;
}

int Term::apply() {
  if (!have) {
    return OK;
  }
  return tcsetattr(STDIN_FILENO, TCSANOW, &prog) == 0 ? OK : ERR;
}

int Term::open_tty() {
  if (tcgetattr(STDIN_FILENO, &orig) != 0) {
    have = false;
    return OK;
  }
  have = true;
  prog = orig;
  prog.c_lflag =
      static_cast<tcflag_t>(prog.c_lflag & ~(ICANON | ECHO));
  prog.c_cc[VMIN] = 1;
  prog.c_cc[VTIME] = 0;
  return apply();
}

int Term::close_tty() {
  if (!have) {
    return OK;
  }
  return tcsetattr(STDIN_FILENO, TCSANOW, &orig) == 0 ? OK : ERR;
}

static int wait_in(int ms) {
  struct pollfd pfd{};
  pfd.fd = STDIN_FILENO;
  pfd.events = POLLIN;
  for (;;) {
    int r = poll(&pfd, 1, ms);
    if (r < 0 && errno == EINTR) {
      continue;
    }
    return r;
  }
}

static int read_byte(int ms) {
  if (wait_in(ms) <= 0) {
    return ERR;
  }
  unsigned char c = 0;
  for (;;) {
    ssize_t n = ::read(STDIN_FILENO, &c, 1);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n != 1) {
      return ERR;
    }
    return c;
  }
}

static int csi_key(int final, int p0, int p1) {
  if (final == 'A') {
    return KEY_UP;
  }
  if (final == 'B') {
    return KEY_DOWN;
  }
  if (final == 'C') {
    return KEY_RIGHT;
  }
  if (final == 'D') {
    return KEY_LEFT;
  }
  if (final == 'H') {
    return KEY_HOME;
  }
  if (final == 'F') {
    return KEY_END;
  }
  if (final == '~') {
    if (p0 == 1 || p0 == 7) {
      return KEY_HOME;
    }
    if (p0 == 2) {
      return KEY_IC;
    }
    if (p0 == 3) {
      return KEY_DC;
    }
    if (p0 == 4 || p0 == 8) {
      return KEY_END;
    }
    if (p0 == 5) {
      return KEY_PPAGE;
    }
    if (p0 == 6) {
      return KEY_NPAGE;
    }
    if (p0 >= 11 && p0 <= 15) {
      return KEY_F(p0 - 10);
    }
    if (p0 >= 17 && p0 <= 21) {
      return KEY_F(p0 - 11);
    }
  }
  (void)p1;
  return ERR;
}

int Term::read_key(WINDOW* win) {
  if (unget_n > 0) {
    return unget[--unget_n];
  }
  int ms = win != nullptr ? win->_delay : -1;
  int c = read_byte(ms);
  if (c == ERR) {
    return ERR;
  }
  int keypad_on = win != nullptr && win->_keypad;
  if (keypad_on && c == 27) {
    if (wait_in(ESCDELAY < 0 ? 0 : ESCDELAY) <= 0) {
      return 27;
    }
    int n = read_byte(0);
    if (n == ERR) {
      return 27;
    }
    if (n != '[' && n != 'O') {
      unget[unget_n < kUnget ? unget_n++ : unget_n - 1] = n;
      return 27;
    }
    int p0 = 0;
    int p1 = 0;
    int which = 0;
    int final = 0;
    for (int i = 0; i < 16; i++) {
      int d = read_byte(20);
      if (d == ERR) {
        return 27;
      }
      if (d >= '0' && d <= '9') {
        if (which == 0) {
          p0 = p0 * 10 + (d - '0');
        } else {
          p1 = p1 * 10 + (d - '0');
        }
        continue;
      }
      if (d == ';') {
        which = 1;
        continue;
      }
      final = d;
      break;
    }
    if (n == 'O' && final >= 'A' && final <= 'D') {
      return csi_key(final, 0, 0);
    }
    if (n == 'O' && final >= 'P' && final <= 'S') {
      return KEY_F(final - 'P' + 1);
    }
    int key = csi_key(final, p0, p1);
    return key == ERR ? 27 : key;
  }
  return c;
}

static void unlink_panel(Panel* p) {
  if (p->below != nullptr) {
    p->below->above = p->above;
  } else {
    g_term.bottom = p->above;
  }
  if (p->above != nullptr) {
    p->above->below = p->below;
  } else {
    g_term.top = p->below;
  }
  p->above = nullptr;
  p->below = nullptr;
}

static void link_top(Panel* p) {
  p->above = nullptr;
  p->below = g_term.top;
  if (g_term.top != nullptr) {
    g_term.top->above = p;
  }
  g_term.top = p;
  if (g_term.bottom == nullptr) {
    g_term.bottom = p;
  }
}

static void link_bottom(Panel* p) {
  p->below = nullptr;
  p->above = g_term.bottom;
  if (g_term.bottom != nullptr) {
    g_term.bottom->below = p;
  }
  g_term.bottom = p;
  if (g_term.top == nullptr) {
    g_term.top = p;
  }
}

static int timed_byte() {
  pollfd pfd{};
  pfd.fd = STDIN_FILENO;
  pfd.events = POLLIN;
  if (poll(&pfd, 1, 200) <= 0) {
    return -1;
  }
  unsigned char c = 0;
  if (read(STDIN_FILENO, &c, 1) != 1) {
    return -1;
  }
  return c;
}

/* Body of a CSI report, not including ESC [. Stops at |final_byte|. */
static int read_csi_body(char* buf, size_t cap, char final_byte) {
  int b = timed_byte();
  if (b != '\033') {
    return -1;
  }
  b = timed_byte();
  if (b != '[') {
    return -1;
  }
  size_t n = 0;
  while (n + 1 < cap) {
    b = timed_byte();
    if (b < 0) {
      return -1;
    }
    buf[n++] = static_cast<char>(b);
    if (b == final_byte) {
      buf[n] = '\0';
      return static_cast<int>(n);
    }
  }
  return -1;
}

/* ESC [ 8 ; rows ; cols t */
static bool parse_text_area(const char* buf, int* rows, int* cols) {
  if (buf[0] != '8' || buf[1] != ';') {
    return false;
  }
  const char* p = buf + 2;
  int r = 0;
  if (*p < '0' || *p > '9') {
    return false;
  }
  while (*p >= '0' && *p <= '9') {
    r = r * 10 + (*p - '0');
    ++p;
  }
  if (*p != ';') {
    return false;
  }
  ++p;
  int c = 0;
  if (*p < '0' || *p > '9') {
    return false;
  }
  while (*p >= '0' && *p <= '9') {
    c = c * 10 + (*p - '0');
    ++p;
  }
  if (*p != 't' || r < 16 || r > 512 || c < 40 || c > 512) {
    return false;
  }
  *rows = r;
  *cols = c;
  return true;
}

/*
 * QEMU virtio-console has no F_SIZE, so TIOCGWINSZ stays 24x80. CSI 18 t
 * asks the terminal for the real text area and does not move the cursor.
 */
static bool probe_text_area(int* rows, int* cols) {
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    return false;
  }
  termios orig{};
  if (tcgetattr(STDIN_FILENO, &orig) != 0) {
    return false;
  }
  termios raw = orig;
  raw.c_lflag = static_cast<tcflag_t>(raw.c_lflag & ~(ICANON | ECHO));
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
    return false;
  }
  bool ok = false;
  static const char req[] = "\033[18t";
  if (write(STDOUT_FILENO, req, sizeof(req) - 1) ==
      static_cast<ssize_t>(sizeof(req) - 1)) {
    char buf[48];
    if (read_csi_body(buf, sizeof(buf), 't') > 0) {
      ok = parse_text_area(buf, rows, cols);
    }
  }
  (void)tcsetattr(STDIN_FILENO, TCSANOW, &orig);
  return ok;
}

static int screen_size(int* rows, int* cols) {
  winsize ws{};
  if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 &&
      ws.ws_col > 0) {
    *rows = ws.ws_row;
    *cols = ws.ws_col;
  } else {
    *rows = 24;
    *cols = 80;
  }
  if (*rows == 24 && *cols == 80) {
    int probed_rows = 0;
    int probed_cols = 0;
    if (probe_text_area(&probed_rows, &probed_cols)) {
      *rows = probed_rows;
      *cols = probed_cols;
      winsize fitted{};
      fitted.ws_row = static_cast<unsigned short>(probed_rows);
      fitted.ws_col = static_cast<unsigned short>(probed_cols);
      (void)ioctl(STDOUT_FILENO, TIOCSWINSZ, &fitted);
    }
  }
  if (*rows > 512) {
    *rows = 512;
  }
  if (*cols > 512) {
    *cols = 512;
  }
  return OK;
}

void free_win(WINDOW* win) {
  if (win == nullptr) {
    return;
  }
  if (win->_owns) {
    delete[] win->_cells;
  }
  delete[] win->_dirty;
  delete win;
}

}  // namespace curio

extern "C" {

WINDOW* stdscr = nullptr;
WINDOW* curscr = nullptr;
WINDOW* newscr = nullptr;
int LINES = 0;
int COLS = 0;
int COLORS = 8;
int COLOR_PAIRS = 64;
int TABSIZE = 8;
int ESCDELAY = 100;

static SCREEN g_screen;

WINDOW* initscr(void) {
  if (stdscr != nullptr) {
    if (curio::g_term.ended) {
      reset_prog_mode();
      curio::g_term.ended = false;
    }
    return stdscr;
  }
  int rows = 24;
  int cols = 80;
  curio::screen_size(&rows, &cols);
  if (curio::g_term.open_tty() == ERR) {
    return nullptr;
  }
  {
    if (curio::term_xterm_acs()) {
      static const char enacs[] = "\033(B\033)0";
      (void)write(STDOUT_FILENO, enacs, sizeof(enacs) - 1);
    } else {
      const char si = '\017';
      (void)write(STDOUT_FILENO, &si, 1);
    }
  }
  curio::term_acs = 0;
  LINES = rows;
  COLS = cols;
  for (int i = 0; i < curio::kPairs; i++) {
    curio::g_term.pairs[i][0] = COLOR_WHITE;
    curio::g_term.pairs[i][1] = COLOR_BLACK;
  }
  stdscr = curio::alloc_win(rows, cols, 0, 0, 1);
  newscr = curio::alloc_win(rows, cols, 0, 0, 1);
  curscr = curio::alloc_win(rows, cols, 0, 0, 1);
  if (stdscr == nullptr || newscr == nullptr || curscr == nullptr) {
    curio::free_win(stdscr);
    curio::free_win(newscr);
    curio::free_win(curscr);
    stdscr = nullptr;
    newscr = nullptr;
    curscr = nullptr;
    return nullptr;
  }
  stdscr->_clear = 1;
  curio::g_term.drew = false;
  return stdscr;
}

int endwin(void) {
  if (stdscr == nullptr) {
    return ERR;
  }
  /* A full-screen program leaves the cursor on the last row. Skipping this
   * when nothing was painted keeps the shell's lines where they were. */
  if (curio::g_term.drew) {
    char tail[40];
    snprintf(tail, sizeof(tail), "%s\033[%d;1H\033[0m\r\n", curio::acs_off_seq(),
             LINES > 0 ? LINES : 1);
    (void)write(STDOUT_FILENO, tail, strlen(tail));
  }
  /* curs_set(0) sent CSI ?25l. The shell prompt is drawn after we return
   * and needs a visible cursor. cursor_vis stays as the program left it so
   * a later refresh can hide it again. */
  if (curio::g_term.cursor_vis == 0) {
    static const char show[] = "\033[?25h";
    (void)write(STDOUT_FILENO, show, sizeof(show) - 1);
  }
  curio::g_term.close_tty();
  curio::g_term.ended = true;
  return OK;
}

int isendwin(void) { return curio::g_term.ended ? TRUE : FALSE; }

SCREEN* newterm(const char* type, FILE* outfd, FILE* infd) {
  (void)type;
  (void)outfd;
  (void)infd;
  if (initscr() == nullptr) {
    return nullptr;
  }
  return &g_screen;
}

SCREEN* set_term(SCREEN* screen) { return screen == nullptr ? &g_screen : screen; }

void delscreen(SCREEN* screen) {
  (void)screen;
  endwin();
}

int refresh(void) { return wrefresh(stdscr); }

int wnoutrefresh(WINDOW* win) { return curio::copy_to_screen(win); }

int wrefresh(WINDOW* win) {
  if (curio::g_term.ended && stdscr != nullptr) {
    reset_prog_mode();
    curio::g_term.ended = false;
    if (curio::g_term.cursor_vis == 0) {
      static const char hide[] = "\033[?25l";
      (void)write(STDOUT_FILENO, hide, sizeof(hide) - 1);
    }
  }
  if (wnoutrefresh(win) == ERR) {
    return ERR;
  }
  return doupdate();
}

int doupdate(void) {
  if (stdscr == nullptr) {
    return ERR;
  }
  curio::g_term.paint();
  return OK;
}

int redrawwin(WINDOW* win) {
  if (touchwin(win) == ERR) {
    return ERR;
  }
  return wrefresh(win);
}

int move(int y, int x) { return wmove(stdscr, y, x); }
int wmove(WINDOW* win, int y, int x) { return curio::move_to(win, y, x); }

int addch(chtype ch) { return curio::add_ch(stdscr, ch); }
int waddch(WINDOW* win, chtype ch) { return curio::add_ch(win, ch); }
int mvaddch(int y, int x, chtype ch) {
  return wmove(stdscr, y, x) == OK ? waddch(stdscr, ch) : ERR;
}
int mvwaddch(WINDOW* win, int y, int x, chtype ch) {
  return wmove(win, y, x) == OK ? waddch(win, ch) : ERR;
}

int addstr(const char* s) { return waddnstr(stdscr, s, -1); }
int addnstr(const char* s, int n) { return waddnstr(stdscr, s, n); }
int waddstr(WINDOW* win, const char* s) { return waddnstr(win, s, -1); }
int waddnstr(WINDOW* win, const char* s, int n) {
  return curio::add_nstr(win, s, n);
}
int mvaddstr(int y, int x, const char* s) {
  return wmove(stdscr, y, x) == OK ? waddstr(stdscr, s) : ERR;
}
int mvwaddstr(WINDOW* win, int y, int x, const char* s) {
  return wmove(win, y, x) == OK ? waddstr(win, s) : ERR;
}
int mvwaddnstr(WINDOW* win, int y, int x, const char* s, int n) {
  return wmove(win, y, x) == OK ? waddnstr(win, s, n) : ERR;
}

static int vwprint(WINDOW* win, const char* fmt, va_list ap) {
  char buf[1024];
  vsnprintf(buf, sizeof(buf), fmt, ap);
  return waddstr(win, buf);
}

int printw(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int st = vwprint(stdscr, fmt, ap);
  va_end(ap);
  return st;
}
int wprintw(WINDOW* win, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int st = vwprint(win, fmt, ap);
  va_end(ap);
  return st;
}
int mvprintw(int y, int x, const char* fmt, ...) {
  if (wmove(stdscr, y, x) == ERR) {
    return ERR;
  }
  va_list ap;
  va_start(ap, fmt);
  int st = vwprint(stdscr, fmt, ap);
  va_end(ap);
  return st;
}
int mvwprintw(WINDOW* win, int y, int x, const char* fmt, ...) {
  if (wmove(win, y, x) == ERR) {
    return ERR;
  }
  va_list ap;
  va_start(ap, fmt);
  int st = vwprint(win, fmt, ap);
  va_end(ap);
  return st;
}

int erase(void) { return werase(stdscr); }
int werase(WINDOW* win) { return curio::erase_win(win); }
int clear(void) { return wclear(stdscr); }
int wclear(WINDOW* win) { return curio::clear_win(win); }
int clrtoeol(void) { return wclrtoeol(stdscr); }
int wclrtoeol(WINDOW* win) { return curio::clear_eol(win); }
int clrtobot(void) { return wclrtobot(stdscr); }
int wclrtobot(WINDOW* win) { return curio::clear_bot(win); }

int attron(attr_t attrs) { return wattron(stdscr, attrs); }
int attroff(attr_t attrs) { return wattroff(stdscr, attrs); }
int attrset(attr_t attrs) { return wattrset(stdscr, attrs); }
int wattron(WINDOW* win, attr_t attrs) { return curio::attr_on(win, attrs); }
int wattroff(WINDOW* win, attr_t attrs) { return curio::attr_off(win, attrs); }
int wattrset(WINDOW* win, attr_t attrs) { return curio::attr_set(win, attrs); }
int standout(void) { return wattron(stdscr, A_STANDOUT); }
int standend(void) { return wattrset(stdscr, A_NORMAL); }
int wstandout(WINDOW* win) { return wattron(win, A_STANDOUT); }
int wstandend(WINDOW* win) { return wattrset(win, A_NORMAL); }
int color_set(short pair, void* opts) { return wcolor_set(stdscr, pair, opts); }
int wcolor_set(WINDOW* win, short pair, void* opts) {
  return curio::set_color(win, pair, opts);
}

int start_color(void) {
  if (stdscr == nullptr) {
    return ERR;
  }
  curio::g_term.colors = true;
  return OK;
}
int has_colors(void) { return curio::g_term.colors ? TRUE : FALSE; }
int can_change_color(void) { return FALSE; }
int init_pair(short pair, short fg, short bg) {
  if (!curio::g_term.colors || pair < 1 || pair >= curio::kPairs) {
    return ERR;
  }
  if ((fg < -1 || fg > COLOR_WHITE) || (bg < -1 || bg > COLOR_WHITE)) {
    return ERR;
  }
  curio::g_term.pairs[pair][0] = fg;
  curio::g_term.pairs[pair][1] = bg;
  return OK;
}
int pair_content(short pair, short* fg, short* bg) {
  if (pair < 0 || pair >= curio::kPairs || fg == nullptr || bg == nullptr) {
    return ERR;
  }
  *fg = curio::g_term.pairs[pair][0];
  *bg = curio::g_term.pairs[pair][1];
  return OK;
}
int use_default_colors(void) {
  curio::g_term.pairs[0][0] = -1;
  curio::g_term.pairs[0][1] = -1;
  return OK;
}
int assume_default_colors(int fg, int bg) {
  curio::g_term.pairs[0][0] = static_cast<short>(fg);
  curio::g_term.pairs[0][1] = static_cast<short>(bg);
  return OK;
}

int box(WINDOW* win, chtype verch, chtype horch) {
  return wborder(win, verch, verch, horch, horch, 0, 0, 0, 0);
}
int wborder(WINDOW* win, chtype ls, chtype rs, chtype ts, chtype bs, chtype tl,
            chtype tr, chtype bl, chtype br) {
  return curio::draw_border(win, ls, rs, ts, bs, tl, tr, bl, br);
}
int hline(chtype ch, int n) { return whline(stdscr, ch, n); }
int whline(WINDOW* win, chtype ch, int n) { return curio::draw_hline(win, ch, n); }
int vline(chtype ch, int n) { return wvline(stdscr, ch, n); }
int wvline(WINDOW* win, chtype ch, int n) { return curio::draw_vline(win, ch, n); }
int mvhline(int y, int x, chtype ch, int n) {
  return wmove(stdscr, y, x) == OK ? whline(stdscr, ch, n) : ERR;
}
int mvwhline(WINDOW* win, int y, int x, chtype ch, int n) {
  return wmove(win, y, x) == OK ? whline(win, ch, n) : ERR;
}
int mvvline(int y, int x, chtype ch, int n) {
  return wmove(stdscr, y, x) == OK ? wvline(stdscr, ch, n) : ERR;
}
int mvwvline(WINDOW* win, int y, int x, chtype ch, int n) {
  return wmove(win, y, x) == OK ? wvline(win, ch, n) : ERR;
}

WINDOW* newwin(int nlines, int ncols, int begy, int begx) {
  if (nlines == 0) {
    nlines = LINES - begy;
  }
  if (ncols == 0) {
    ncols = COLS - begx;
  }
  if (begy < 0 || begx < 0 || nlines <= 0 || ncols <= 0) {
    return nullptr;
  }
  return curio::alloc_win(nlines, ncols, begy, begx, 1);
}
WINDOW* subwin(WINDOW* orig, int nlines, int ncols, int begy, int begx) {
  if (orig == nullptr) {
    return nullptr;
  }
  return curio::make_sub(orig, nlines, ncols, begy - orig->_begy,
                         begx - orig->_begx, begy, begx);
}
WINDOW* derwin(WINDOW* orig, int nlines, int ncols, int y, int x) {
  if (orig == nullptr) {
    return nullptr;
  }
  return curio::make_sub(orig, nlines, ncols, y, x, orig->_begy + y,
                         orig->_begx + x);
}
int delwin(WINDOW* win) {
  if (win == nullptr || win == stdscr || win == curscr || win == newscr) {
    return ERR;
  }
  curio::free_win(win);
  return OK;
}
int mvwin(WINDOW* win, int y, int x) {
  if (win == nullptr || win->_sub || y < 0 || x < 0) {
    return ERR;
  }
  win->_begy = static_cast<short>(y);
  win->_begx = static_cast<short>(x);
  touchwin(win);
  return OK;
}

int scrollok(WINDOW* win, int bf) {
  if (win == nullptr) {
    return ERR;
  }
  win->_scroll = bf ? 1 : 0;
  return OK;
}
int scroll(WINDOW* win) { return wscrl(win, 1); }
int scrl(int n) { return wscrl(stdscr, n); }
int wscrl(WINDOW* win, int n) { return curio::scroll_lines(win, n); }
int leaveok(WINDOW* win, int bf) {
  if (win == nullptr) {
    return ERR;
  }
  win->_leaveok = bf ? 1 : 0;
  return OK;
}
int clearok(WINDOW* win, int bf) {
  if (win == nullptr) {
    return ERR;
  }
  win->_clear = bf ? 1 : 0;
  return OK;
}
int idlok(WINDOW* win, int bf) {
  (void)bf;
  return win == nullptr ? ERR : OK;
}
int idcok(WINDOW* win, int bf) {
  (void)bf;
  return win == nullptr ? ERR : OK;
}
int immedok(WINDOW* win, int bf) {
  if (win == nullptr) {
    return ERR;
  }
  win->_immed = bf ? 1 : 0;
  return OK;
}
int syncok(WINDOW* win, int bf) {
  if (win == nullptr) {
    return ERR;
  }
  win->_sync = bf ? 1 : 0;
  return OK;
}
int keypad(WINDOW* win, int bf) {
  if (win == nullptr) {
    return ERR;
  }
  win->_keypad = bf ? 1 : 0;
  return OK;
}
int nodelay(WINDOW* win, int bf) {
  if (win == nullptr) {
    return ERR;
  }
  win->_delay = bf ? 0 : -1;
  return OK;
}
int notimeout(WINDOW* win, int bf) {
  (void)win;
  (void)bf;
  return OK;
}
void timeout(int delay) { wtimeout(stdscr, delay); }
void wtimeout(WINDOW* win, int delay) {
  if (win != nullptr) {
    win->_delay = delay;
  }
}
int meta(WINDOW* win, int bf) {
  (void)win;
  (void)bf;
  return OK;
}
int intrflush(WINDOW* win, int bf) {
  (void)win;
  (void)bf;
  return OK;
}

static int set_lflag(tcflag_t clear, tcflag_t set) {
  if (!curio::g_term.have) {
    return OK;
  }
  curio::g_term.prog.c_lflag =
      static_cast<tcflag_t>((curio::g_term.prog.c_lflag & ~clear) | set);
  return curio::g_term.apply();
}

int cbreak(void) {
  if (!curio::g_term.have) {
    return OK;
  }
  curio::g_term.prog.c_cc[VMIN] = 1;
  curio::g_term.prog.c_cc[VTIME] = 0;
  return set_lflag(ICANON, 0);
}
int nocbreak(void) { return set_lflag(0, ICANON); }
int raw(void) {
  if (!curio::g_term.have) {
    return OK;
  }
  curio::g_term.prog.c_lflag = static_cast<tcflag_t>(
      curio::g_term.prog.c_lflag & ~(ICANON | ECHO | ISIG));
  curio::g_term.prog.c_iflag = static_cast<tcflag_t>(
      curio::g_term.prog.c_iflag & ~(IXON | ICRNL));
  curio::g_term.prog.c_oflag =
      static_cast<tcflag_t>(curio::g_term.prog.c_oflag & ~OPOST);
  curio::g_term.prog.c_cc[VMIN] = 1;
  curio::g_term.prog.c_cc[VTIME] = 0;
  return curio::g_term.apply();
}
int noraw(void) {
  if (!curio::g_term.have) {
    return OK;
  }
  curio::g_term.prog.c_lflag =
      static_cast<tcflag_t>(curio::g_term.prog.c_lflag | ISIG);
  curio::g_term.prog.c_oflag =
      static_cast<tcflag_t>(curio::g_term.prog.c_oflag | OPOST);
  return cbreak();
}
int echo(void) {
  curio::g_term.echo_on = true;
  return OK;
}
int noecho(void) {
  curio::g_term.echo_on = false;
  return OK;
}
int nl(void) {
  if (!curio::g_term.have) {
    return OK;
  }
  curio::g_term.prog.c_iflag =
      static_cast<tcflag_t>(curio::g_term.prog.c_iflag | ICRNL);
  curio::g_term.prog.c_oflag =
      static_cast<tcflag_t>(curio::g_term.prog.c_oflag | ONLCR);
  return curio::g_term.apply();
}
int nonl(void) {
  if (!curio::g_term.have) {
    return OK;
  }
  curio::g_term.prog.c_iflag =
      static_cast<tcflag_t>(curio::g_term.prog.c_iflag & ~ICRNL);
  curio::g_term.prog.c_oflag =
      static_cast<tcflag_t>(curio::g_term.prog.c_oflag & ~ONLCR);
  return curio::g_term.apply();
}

int curs_set(int visibility) {
  int prev = curio::g_term.cursor_vis;
  curio::g_term.cursor_vis = visibility;
  const char* seq = visibility == 0 ? "\033[?25l" : "\033[?25h";
  (void)write(STDOUT_FILENO, seq, strlen(seq));
  return prev;
}
int beep(void) {
  curio::g_term.beep();
  return OK;
}
int flash(void) { return beep(); }

int wgetch(WINDOW* win) {
  if (win == nullptr || stdscr == nullptr) {
    return ERR;
  }
  int ch = curio::g_term.read_key(win);
  if (ch == ERR) {
    return ERR;
  }
  if (curio::g_term.echo_on && ch >= 32 && ch < 127) {
    waddch(win, static_cast<chtype>(ch));
    wrefresh(win);
  }
  return ch;
}
int getch(void) { return wgetch(stdscr); }
int mvgetch(int y, int x) {
  return wmove(stdscr, y, x) == OK ? wgetch(stdscr) : ERR;
}
int mvwgetch(WINDOW* win, int y, int x) {
  return wmove(win, y, x) == OK ? wgetch(win) : ERR;
}
int ungetch(int ch) {
  if (curio::g_term.unget_n >= curio::kUnget) {
    return ERR;
  }
  curio::g_term.unget[curio::g_term.unget_n++] = ch;
  return OK;
}
int flushinp(void) {
  curio::g_term.unget_n = 0;
  while (curio::read_byte(0) != ERR) {
  }
  return OK;
}

chtype winch(WINDOW* win) {
  if (win == nullptr || win->_cury < 0 || win->_curx < 0 ||
      win->_cury >= win->_maxy || win->_curx >= win->_maxx) {
    return static_cast<chtype>(ERR);
  }
  return *curio::at(win, win->_cury, win->_curx);
}
chtype inch(void) { return winch(stdscr); }
chtype mvinch(int y, int x) {
  return wmove(stdscr, y, x) == OK ? inch() : static_cast<chtype>(ERR);
}
chtype mvwinch(WINDOW* win, int y, int x) {
  return wmove(win, y, x) == OK ? winch(win) : static_cast<chtype>(ERR);
}

int insch(chtype ch) { return winsch(stdscr, ch); }
int winsch(WINDOW* win, chtype ch) { return curio::insert_ch(win, ch); }
int delch(void) { return wdelch(stdscr); }
int wdelch(WINDOW* win) { return curio::delete_ch(win); }
int insertln(void) { return winsdelln(stdscr, 1); }
int winsertln(WINDOW* win) { return winsdelln(win, 1); }
int deleteln(void) { return winsdelln(stdscr, -1); }
int wdeleteln(WINDOW* win) { return winsdelln(win, -1); }
int insdelln(int n) { return winsdelln(stdscr, n); }
int winsdelln(WINDOW* win, int n) { return curio::insert_lines(win, n); }

int winnstr(WINDOW* win, char* s, int n) { return curio::read_nstr(win, s, n); }
int winstr(WINDOW* win, char* s) { return winnstr(win, s, 256); }
int innstr(char* s, int n) { return winnstr(stdscr, s, n); }
int instr(char* s) { return winstr(stdscr, s); }

int touchwin(WINDOW* win) { return wtouchln(win, 0, win == nullptr ? 0 : win->_maxy, 1); }
int wtouchln(WINDOW* win, int start, int count, int changed) {
  if (win == nullptr || win->_dirty == nullptr || start < 0 || count < 0 ||
      start + count > win->_maxy) {
    return ERR;
  }
  for (int i = 0; i < count; i++) {
    win->_dirty[start + i] = changed ? 1 : 0;
  }
  return OK;
}
int overlay(const WINDOW* src, WINDOW* dst) {
  if (src == nullptr || dst == nullptr) {
    return ERR;
  }
  curio::copy_overlap(src, dst, 0);
  return OK;
}
int overwrite(const WINDOW* src, WINDOW* dst) {
  if (src == nullptr || dst == nullptr) {
    return ERR;
  }
  curio::copy_overlap(src, dst, 1);
  return OK;
}

int def_prog_mode(void) {
  if (!curio::g_term.have) {
    return OK;
  }
  return tcgetattr(STDIN_FILENO, &curio::g_term.prog) == 0 ? OK : ERR;
}
int reset_prog_mode(void) { return curio::g_term.apply(); }
int savetty(void) {
  if (!curio::g_term.have) {
    return OK;
  }
  if (tcgetattr(STDIN_FILENO, &curio::g_term.saved) != 0) {
    return ERR;
  }
  curio::g_term.have_saved = true;
  return OK;
}
int resetty(void) {
  if (!curio::g_term.have || !curio::g_term.have_saved) {
    return OK;
  }
  return tcsetattr(STDIN_FILENO, TCSANOW, &curio::g_term.saved) == 0 ? OK : ERR;
}
int baudrate(void) { return 38400; }
char erasechar(void) { return 127; }
char killchar(void) { return 21; }
int has_ic(void) { return TRUE; }
int has_il(void) { return TRUE; }
const char* longname(void) { return "curio vt100"; }
const char* termname(void) { return "curio"; }
const char* keyname(int key) {
  static char buf[16];
  if (key == KEY_UP) {
    return "KEY_UP";
  }
  if (key == KEY_DOWN) {
    return "KEY_DOWN";
  }
  if (key == KEY_LEFT) {
    return "KEY_LEFT";
  }
  if (key == KEY_RIGHT) {
    return "KEY_RIGHT";
  }
  if (key > 32 && key < 127) {
    buf[0] = static_cast<char>(key);
    buf[1] = '\0';
    return buf;
  }
  snprintf(buf, sizeof(buf), "KEY_%d", key);
  return buf;
}
int has_key(int key) {
  return (key == KEY_UP || key == KEY_DOWN || key == KEY_LEFT ||
          key == KEY_RIGHT || key == KEY_HOME || key == KEY_END ||
          key == KEY_NPAGE || key == KEY_PPAGE || key == KEY_DC ||
          key == KEY_BACKSPACE)
             ? TRUE
             : FALSE;
}
int napms(int ms) {
  if (ms > 0) {
    struct pollfd pfd{};
    pfd.fd = -1;
    (void)poll(&pfd, 0, ms);
  }
  return OK;
}
int delay_output(int ms) { return napms(ms); }
int is_term_resized(int lines, int cols) {
  return (lines != LINES || cols != COLS) ? TRUE : FALSE;
}
int resizeterm(int lines, int cols) {
  return (lines == LINES && cols == COLS) ? OK : ERR;
}
int wresize(WINDOW* win, int lines, int cols) {
  (void)win;
  (void)lines;
  (void)cols;
  return ERR;
}

PANEL* new_panel(WINDOW* win) {
  if (win == nullptr) {
    return nullptr;
  }
  curio::Panel* pan = new (std::nothrow) curio::Panel();
  if (pan == nullptr) {
    return nullptr;
  }
  pan->win = win;
  pan->hidden = 0;
  pan->above = nullptr;
  pan->below = nullptr;
  curio::link_top(pan);
  return reinterpret_cast<PANEL*>(pan);
}
int del_panel(PANEL* pan) {
  if (pan == nullptr) {
    return ERR;
  }
  curio::Panel* p = reinterpret_cast<curio::Panel*>(pan);
  curio::unlink_panel(p);
  delete p;
  return OK;
}
int hide_panel(PANEL* pan) {
  if (pan == nullptr) {
    return ERR;
  }
  reinterpret_cast<curio::Panel*>(pan)->hidden = 1;
  return OK;
}
int show_panel(PANEL* pan) {
  if (pan == nullptr) {
    return ERR;
  }
  curio::Panel* p = reinterpret_cast<curio::Panel*>(pan);
  p->hidden = 0;
  curio::unlink_panel(p);
  curio::link_top(p);
  return OK;
}
int top_panel(PANEL* pan) {
  if (pan == nullptr) {
    return ERR;
  }
  curio::Panel* p = reinterpret_cast<curio::Panel*>(pan);
  curio::unlink_panel(p);
  curio::link_top(p);
  return OK;
}
int bottom_panel(PANEL* pan) {
  if (pan == nullptr) {
    return ERR;
  }
  curio::Panel* p = reinterpret_cast<curio::Panel*>(pan);
  curio::unlink_panel(p);
  curio::link_bottom(p);
  return OK;
}
int update_panels(void) {
  if (stdscr != nullptr) {
    wnoutrefresh(stdscr);
  }
  for (curio::Panel* p = curio::g_term.bottom; p != nullptr; p = p->above) {
    if (!p->hidden && p->win != nullptr) {
      wnoutrefresh(p->win);
    }
  }
  return OK;
}
WINDOW* panel_window(const PANEL* pan) {
  if (pan == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<const curio::Panel*>(pan)->win;
}
int replace_panel(PANEL* pan, WINDOW* win) {
  if (pan == nullptr || win == nullptr) {
    return ERR;
  }
  reinterpret_cast<curio::Panel*>(pan)->win = win;
  return OK;
}
int move_panel(PANEL* pan, int starty, int startx) {
  WINDOW* win = panel_window(pan);
  return win == nullptr ? ERR : mvwin(win, starty, startx);
}
int panel_hidden(const PANEL* pan) {
  if (pan == nullptr) {
    return ERR;
  }
  return reinterpret_cast<const curio::Panel*>(pan)->hidden ? TRUE : FALSE;
}
PANEL* panel_above(const PANEL* pan) {
  if (pan == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<PANEL*>(
      reinterpret_cast<const curio::Panel*>(pan)->above);
}
PANEL* panel_below(const PANEL* pan) {
  if (pan == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<PANEL*>(
      reinterpret_cast<const curio::Panel*>(pan)->below);
}

}  // extern "C"
