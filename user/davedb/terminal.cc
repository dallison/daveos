// SPDX-License-Identifier: Apache-2.0

#include "terminal.h"

#include "target.h"

#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>

namespace davedb {

namespace {

// How long a lone ESC waits to see whether it starts a sequence.
constexpr int kEscapeTimeoutMs = 80;

struct EscapeSequence {
  std::string_view bytes;  // after the ESC
  Key key;
};

constexpr EscapeSequence kEscapeSequences[] = {
    {"[A", Key::Up},          {"[B", Key::Down},
    {"[C", Key::Right},       {"[D", Key::Left},
    {"OA", Key::Up},          {"OB", Key::Down},
    {"OC", Key::Right},       {"OD", Key::Left},
    {"[H", Key::Home},        {"[F", Key::End},
    {"OH", Key::Home},        {"OF", Key::End},
    {"[1~", Key::Home},       {"[4~", Key::End},
    {"[7~", Key::Home},       {"[8~", Key::End},
    {"[3~", Key::Delete},     {"[5~", Key::PageUp},
    {"[6~", Key::PageDown},   {"[1;5C", Key::WordRight},
    {"[1;5D", Key::WordLeft}, {"[1;3C", Key::WordRight},
    {"[1;3D", Key::WordLeft}, {"[5C", Key::WordRight},
    {"[5D", Key::WordLeft},   {"Oc", Key::WordRight},
    {"Od", Key::WordLeft},
};

}  // namespace

Terminal::Terminal(int in_fd, int out_fd) : in_(in_fd), out_(out_fd) {
  interactive_ = isatty(in_) != 0 && isatty(out_) != 0;
}

Terminal::~Terminal() { leave_raw(); }

void Terminal::force_interactive(int columns, int rows) {
  interactive_ = true;
  forced_ = true;
  forced_columns_ = columns;
  forced_rows_ = rows;
}

int Terminal::columns() const {
  if (forced_) {
    return forced_columns_;
  }
  winsize ws{};
  if (ioctl(out_, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
    return ws.ws_col;
  }
  return 80;
}

int Terminal::rows() const {
  if (forced_) {
    return forced_rows_;
  }
  winsize ws{};
  if (ioctl(out_, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) {
    return ws.ws_row;
  }
  return 24;
}

void Terminal::enter_raw() {
  if (raw_ || forced_ || !interactive_) {
    return;
  }
  if (tcgetattr(in_, &saved_) != 0) {
    return;
  }
  have_saved_ = true;
  termios raw = saved_;
  raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG | IEXTEN);
  raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL | INLCR);
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(in_, TCSANOW, &raw) == 0) {
    raw_ = true;
  }
}

void Terminal::leave_raw() {
  if (!raw_ || !have_saved_) {
    return;
  }
  (void)tcsetattr(in_, TCSANOW, &saved_);
  raw_ = false;
}

int Terminal::read_byte(int timeout_ms) {
  for (;;) {
    if (timeout_ms >= 0) {
      pollfd pfd{};
      pfd.fd = in_;
      pfd.events = POLLIN;
      int ready = poll(&pfd, 1, timeout_ms);
      if (ready == 0) {
        return -2;
      }
      if (ready < 0) {
        if (errno == EINTR && !interrupt_requested()) {
          continue;
        }
        return errno == EINTR ? 3 : -1;
      }
    }
    unsigned char c = 0;
    ssize_t n = read(in_, &c, 1);
    if (n == 1) {
      return c;
    }
    if (n < 0 && errno == EINTR) {
      if (interrupt_requested()) {
        return 3;  // SIGINT while typing reads as Ctrl-C
      }
      continue;
    }
    return -1;
  }
}

KeyPress Terminal::read_escape() {
  int next = read_byte(kEscapeTimeoutMs);
  if (next < 0) {
    return KeyPress{};  // a lone ESC does nothing
  }
  if (next == 0x7f || next == 0x08) {
    return KeyPress{Key::MetaBackspace, 0, {}};
  }
  if (next != '[' && next != 'O') {
    KeyPress k;
    k.key = Key::Meta;
    k.ch = static_cast<char>(next >= 'A' && next <= 'Z' ? next - 'A' + 'a'
                                                         : next);
    return k;
  }
  std::string seq(1, static_cast<char>(next));
  // CSI: parameter bytes, then one final byte in '@'..'~'. SS3: one byte.
  for (int i = 0; i < 12; i++) {
    int b = read_byte(kEscapeTimeoutMs);
    if (b < 0) {
      break;
    }
    seq.push_back(static_cast<char>(b));
    if (next == 'O' || (b >= 0x40 && b <= 0x7e)) {
      break;
    }
  }
  for (const EscapeSequence& e : kEscapeSequences) {
    if (e.bytes == seq) {
      return KeyPress{e.key, 0, {}};
    }
  }
  return KeyPress{};
}

KeyPress Terminal::read_key() {
  int b = read_byte(-1);
  if (b < 0) {
    return KeyPress{Key::Eof, 0, {}};
  }
  switch (b) {
    case 0x1b:
      return read_escape();
    case '\r':
    case '\n':
      return KeyPress{Key::Enter, 0, {}};
    case '\t':
      return KeyPress{Key::Tab, 0, {}};
    case 0x7f:
    case 0x08:
      return KeyPress{Key::Backspace, 0, {}};
    case 0x03:
      clear_interrupt();
      return KeyPress{Key::Interrupt, 0, {}};
    default:
      break;
  }
  if (b < 0x20) {
    return KeyPress{Key::Ctrl, static_cast<char>(b + 'a' - 1), {}};
  }
  KeyPress k;
  k.key = Key::Char;
  k.text.push_back(static_cast<char>(b));
  // The rest of a multi-byte UTF-8 character.
  int more = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : b >= 0xc0 ? 1 : 0;
  for (int i = 0; i < more; i++) {
    int c = read_byte(kEscapeTimeoutMs);
    if (c < 0x80 || c > 0xbf) {
      break;
    }
    k.text.push_back(static_cast<char>(c));
  }
  return k;
}

bool Terminal::read_plain_line(std::string* line) {
  line->clear();
  for (;;) {
    int b = read_byte(-1);
    if (b < 0) {
      return !line->empty();
    }
    if (b == '\n') {
      return true;
    }
    if (b != '\r') {
      line->push_back(static_cast<char>(b));
    }
  }
}

void Terminal::write(std::string_view text) {
  const char* p = text.data();
  size_t left = text.size();
  while (left > 0) {
    ssize_t n = ::write(out_, p, left);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return;
    }
    p += n;
    left -= static_cast<size_t>(n);
  }
}

void Output::begin_command() {
  lines_ = 0;
  cut_ = false;
}

void Output::more_prompt() {
  term_.write("--More-- (Enter: line, Space: page, q: stop) ");
  term_.enter_raw();
  KeyPress k = term_.read_key();
  term_.leave_raw();
  term_.write("\r\033[K");
  if (k.key == Key::Enter) {
    lines_--;  // one more line
  } else if (k.key == Key::Interrupt || k.key == Key::Eof ||
             (k.key == Key::Char && (k.text == "q" || k.text == "Q"))) {
    cut_ = true;
  } else {
    lines_ = 0;
  }
}

void Output::write(std::string_view text) {
  if (sink_ != nullptr) {
    sink_->append(text);
    return;
  }
  if (cut_) {
    return;
  }
  if (!paging_ || !term_.interactive()) {
    term_.write(text);
    return;
  }
  int rows = height_ > 0 ? height_ : term_.rows();
  int cols = term_.columns();
  size_t start = 0;
  for (size_t i = 0; i < text.size() && !cut_; i++) {
    bool newline = text[i] == '\n';
    if (!newline) {
      // Continuation bytes of a UTF-8 character take no column.
      if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80) {
        column_++;
      }
      if (column_ <= cols) {
        continue;
      }
    }
    // A full line: finished by a newline, or wrapped by the terminal.
    size_t end = newline ? i + 1 : i;
    term_.write(text.substr(start, end - start));
    start = end;
    column_ = newline ? 0 : 1;
    lines_++;
    if (rows > 2 && lines_ >= rows - 1) {
      more_prompt();
    }
  }
  if (!cut_ && start < text.size()) {
    term_.write(text.substr(start));
  }
}

}  // namespace davedb
