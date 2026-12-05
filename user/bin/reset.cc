/*
 * /bin/reset — restore a sane tty and reset the VT (ESC c).
 *
 * Use when the terminal is garbled (bad attrs, stuck escape state, etc.).
 * dave-terminal honors ESC c as a full clear + attribute reset.
 */
#include <termios.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

namespace {

bool write_all(int fd, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(fd, p, n);
    if (w < 0) {
      return false;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

void restore_tty(int fd) {
  if (!::isatty(fd)) {
    return;
  }
  termios t{};
  if (::tcgetattr(fd, &t) != 0) {
    return;
  }
  // Cooked-ish defaults: line discipline on, echo on, signals on.
  t.c_iflag |= ICRNL;
  t.c_iflag &= static_cast<tcflag_t>(~(IGNCR | INLCR));
  t.c_oflag |= OPOST | ONLCR;
  t.c_lflag |= ICANON | ECHO | ISIG | ECHOE | ECHOK | IEXTEN;
  t.c_lflag &= static_cast<tcflag_t>(~(ECHOCTL | ECHONL));
  t.c_cc[VMIN] = 1;
  t.c_cc[VTIME] = 0;
  (void)::tcsetattr(fd, TCSANOW, &t);
}

}  // namespace

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  restore_tty(STDIN_FILENO);
  restore_tty(STDOUT_FILENO);

  // RIS + SGR reset + clear screen + home (belt and braces for other VTs).
  static const char seq[] = "\033c\033[0m\033[H\033[2J";
  if (!write_all(STDOUT_FILENO, seq, sizeof(seq) - 1)) {
    std::perror("reset");
    return 1;
  }
  return 0;
}
