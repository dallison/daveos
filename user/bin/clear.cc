/*
 * /bin/clear — clear the screen and home the cursor.
 *
 * Uses the termcap cl capability for $TERM, and falls back to CSI H / CSI 2 J
 * when the database is missing.
 */
#include <termcap.h>
#include <unistd.h>

#include <cstdlib>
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

int outc(int c) {
  unsigned char ch = static_cast<unsigned char>(c);
  return static_cast<int>(::write(STDOUT_FILENO, &ch, 1));
}

}  // namespace

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;

  const char* term = std::getenv("TERM");
  if (term == nullptr || term[0] == '\0') {
    term = "vt100";
  }
  char tbuf[2048];
  if (tgetent(tbuf, term) == 1) {
    char area[256];
    char* ap = area;
    char* cl = tgetstr("cl", &ap);
    if (cl != nullptr) {
      tputs(cl, 1, outc);
      char* e3 = tgetstr("E3", &ap);
      if (e3 != nullptr) {
        tputs(e3, 1, outc);
      }
      return 0;
    }
  }

  static const char seq[] = "\033[H\033[2J";
  if (!write_all(STDOUT_FILENO, seq, sizeof(seq) - 1)) {
    return 1;
  }
  return 0;
}
