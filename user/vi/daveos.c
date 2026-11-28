/*
 * DaveOS terminal and OS support for STEVIE (vi).
 */

#include "stevie.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>

#define BSIZE 4096

static char outbuf[BSIZE];
static int bpos = 0;

static unsigned char pending_stack[32];
static int pending_top = 0;

static void push_pending(unsigned char c) {
  if (pending_top < (int)sizeof(pending_stack)) {
    pending_stack[pending_top++] = c;
  }
}

static int wait_input(int timeout_ms) {
  if (pending_top > 0) {
    return 1;
  }
  struct pollfd pfd;
  pfd.fd = STDIN_FILENO;
  pfd.events = POLLIN;
  pfd.revents = 0;
  int r = poll(&pfd, 1, timeout_ms);
  return (r > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) ? 1 : 0;
}

static int read_raw_byte(void) {
  if (pending_top > 0) {
    return pending_stack[--pending_top];
  }
  for (;;) {
    unsigned char c = 0;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n == 1) {
      return (int)c;
    }
    if (n == 0) {
      return -1;
    }
    if (errno != EINTR) {
      return -1;
    }
  }
}

void flushbuf(void) {
  int off = 0;
  while (off < bpos) {
    ssize_t n = write(STDOUT_FILENO, outbuf + off, (size_t)(bpos - off));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
    off += (int)n;
  }
  bpos = 0;
}

void outchar(char c) {
  outbuf[bpos++] = c;
  if (bpos >= BSIZE) {
    flushbuf();
  }
}

void outstr(const char *s) {
  while (*s) {
    outchar(*s++);
  }
}

void beep(void) {
  if (RedrawingDisabled) {
    return;
  }
  if (P(P_VB)) {
    outstr(T_TI);
    outstr(T_TP);
    flushbuf();
  } else {
    outchar('\007');
    flushbuf();
  }
}

void delay(void) {
  flushbuf();
  (void)poll(NULL, 0, 150);
}

void set_ostate(void) { flushbuf(); }

void set_nstate(void) {}

static volatile sig_atomic_t g_got_winch = 0;

static void on_sigwinch(int sig) {
  (void)sig;
  g_got_winch = 1;
}

/* Apply TIOCGWINSZ (and optional LINES/COLUMNS) to Rows/Columns. */
static int read_winsize(int *rows_out, int *cols_out) {
  int rows = 24;
  int cols = 80;
  struct winsize ws;

  if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) {
    if (ws.ws_row > 0) {
      rows = (int)ws.ws_row;
    }
    if (ws.ws_col > 0) {
      cols = (int)ws.ws_col;
    }
  }

  const char *env_lines = getenv("LINES");
  if (env_lines != NULL && env_lines[0] != '\0') {
    int v = atoi(env_lines);
    if (v >= 5 && v <= 512) {
      rows = v;
    }
  }
  const char *env_cols = getenv("COLUMNS");
  if (env_cols != NULL && env_cols[0] != '\0') {
    int v = atoi(env_cols);
    if (v >= 20 && v <= (int)MAX_COLUMNS) {
      cols = v;
    }
  }
  if (cols > (int)MAX_COLUMNS) {
    cols = (int)MAX_COLUMNS;
  }
  if (rows < 5) {
    rows = 5;
  }
  if (cols < 20) {
    cols = 20;
  }
  *rows_out = rows;
  *cols_out = cols;
  return 0;
}

static void apply_winsize(int redraw) {
  int rows = 0;
  int cols = 0;
  (void)read_winsize(&rows, &cols);
  if (rows == Rows && cols == Columns) {
    return;
  }
  Columns = cols;
  P(P_LI) = Rows = rows;
  P(P_SS) = Rows / 2;
  if (P(P_SS) < 1) {
    P(P_SS) = 1;
  }
  if (redraw) {
    screenalloc();
    s_clear();
    S_NOT_VALID;
    s_refresh(NOT_VALID);
  }
}

void check_winsize(void) {
  if (g_got_winch) {
    g_got_winch = 0;
    apply_winsize(1);
  }
}

void windinit(void) {
  apply_winsize(0);
  (void)signal(SIGINT, SIG_IGN);
  (void)signal(SIGWINCH, on_sigwinch);
}

void windexit(int r) {
  outstr(T_TP);
  flushbuf();
  exit(r);
}

static void out_dec(int v) {
  char digits[12];
  int n = 0;
  if (v <= 0) {
    outchar('0');
    return;
  }
  while (v > 0 && n < (int)sizeof(digits)) {
    digits[n++] = (char)('0' + (v % 10));
    v /= 10;
  }
  while (n > 0) {
    outchar(digits[--n]);
  }
}

void windgoto(int r, int c) {
  outchar('\033');
  outchar('[');
  out_dec(r + 1);
  outchar(';');
  out_dec(c + 1);
  outchar('H');
}

FILE *fopenb(const char *fname, const char *mode) { return fopen(fname, mode); }

int stevie_isascii(int c) { return (c & ~0x7f) == 0; }

/*
 * Decode keyboard input, translating Backspace (0x7f) and ANSI CSI cursor /
 * navigation escape sequences while keeping bare <ESC> responsive and safe
 * for pasted / scripted input like "ihello\033:wq\n".
 */
int inchar(void) {
  flushbuf();

  int b = read_raw_byte();
  if (b < 0) {
    getout(0);
    return ESC;
  }
  if (b == 0x7f) {
    return BS;
  }
  if (b != ESC) {
    return b;
  }

  if (!wait_input(40)) {
    return ESC;
  }

  unsigned char seq[16];
  int k = 0;
  int c1 = read_raw_byte();
  if (c1 < 0) {
    return ESC;
  }
  seq[k++] = (unsigned char)c1;

  if (c1 != '[') {
    push_pending((unsigned char)c1);
    return ESC;
  }

  if (!wait_input(40)) {
    push_pending((unsigned char)c1);
    return ESC;
  }

  int c2 = read_raw_byte();
  if (c2 < 0) {
    push_pending((unsigned char)c1);
    return ESC;
  }
  seq[k++] = (unsigned char)c2;

  /* "<ESC>[[" is exit-insert followed by "[[" (previous function), not CSI. */
  if (c2 == '[') {
    for (int i = k - 1; i >= 0; i--) {
      push_pending(seq[i]);
    }
    return ESC;
  }

  int param = 0;
  int cur = c2;
  while ((cur >= '0' && cur <= '9') || cur == ';') {
    if (cur >= '0' && cur <= '9') {
      param = param * 10 + (cur - '0');
    } else {
      param = 0;
    }
    if (k >= (int)sizeof(seq) - 1 || !wait_input(40)) {
      for (int i = k - 1; i >= 0; i--) {
        push_pending(seq[i]);
      }
      return ESC;
    }
    cur = read_raw_byte();
    if (cur < 0) {
      for (int i = k - 1; i >= 0; i--) {
        push_pending(seq[i]);
      }
      return ESC;
    }
    seq[k++] = (unsigned char)cur;
  }

  switch (cur) {
    case 'A':
      return K_UARROW;
    case 'B':
      return K_DARROW;
    case 'C':
      return K_RARROW;
    case 'D':
      return K_LARROW;
    case 'H':
      return K_HOME;
    case 'F':
      return K_END;
    case '~':
      switch (param) {
        case 1:
        case 7:
          return K_HOME;
        case 2:
          return K_INSERT;
        case 3:
          return K_DEL;
        case 4:
        case 8:
          return K_END;
        case 5:
          return K_PGUP;
        case 6:
          return K_PGDN;
        default:
          return -1;
      }
    default:
      if (cur < 0x40 || cur > 0x7e) {
        for (int i = k - 1; i >= 0; i--) {
          push_pending(seq[i]);
        }
        return ESC;
      }
      return -1;
  }
}
