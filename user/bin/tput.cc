/*
 * /bin/tput — query or emit a termcap capability.
 *
 *   tput clear | cols | lines | bel | bold | smso | rmso | sgr0 | home
 *   tput cup ROW COL
 *   tput CAP          two-letter termcap id, or a name above
 */
#include <sys/ioctl.h>
#include <termcap.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string_view>

namespace {

int outc(int c) {
  unsigned char ch = static_cast<unsigned char>(c);
  return static_cast<int>(::write(STDOUT_FILENO, &ch, 1));
}

const char* cap_name(std::string_view name) {
  if (name == "clear") {
    return "cl";
  }
  if (name == "cols") {
    return "co";
  }
  if (name == "lines") {
    return "li";
  }
  if (name == "bel") {
    return "bl";
  }
  if (name == "bold") {
    return "md";
  }
  if (name == "smso") {
    return "so";
  }
  if (name == "rmso") {
    return "se";
  }
  if (name == "sgr0") {
    return "me";
  }
  if (name == "home") {
    return "ho";
  }
  if (name == "el") {
    return "ce";
  }
  if (name == "ed") {
    return "cd";
  }
  if (name == "smcup") {
    return "ti";
  }
  if (name == "rmcup") {
    return "te";
  }
  if (name == "civis") {
    return "vi";
  }
  if (name == "cnorm") {
    return "ve";
  }
  if (name == "cup") {
    return "cm";
  }
  if (name.size() == 2) {
    return nullptr;  // caller uses the two-letter id
  }
  return nullptr;
}

std::optional<int> winsize_dim(bool cols) {
  struct winsize ws{};
  if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) {
    return std::nullopt;
  }
  if (cols) {
    if (ws.ws_col == 0) {
      return std::nullopt;
    }
    return static_cast<int>(ws.ws_col);
  }
  if (ws.ws_row == 0) {
    return std::nullopt;
  }
  return static_cast<int>(ws.ws_row);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::println(stderr, "usage: tput CAP [ARGS]");
    return 1;
  }

  const char* term = std::getenv("TERM");
  if (term == nullptr || term[0] == '\0') {
    term = "vt100";
  }
  char tbuf[2048];
  int ent = tgetent(tbuf, term);
  if (ent < 0) {
    std::println(stderr, "tput: cannot open termcap database");
    return 1;
  }
  if (ent == 0) {
    std::println(stderr, "tput: unknown terminal '{}'", term);
    return 1;
  }

  std::string_view arg = argv[1];
  const char* mapped = cap_name(arg);
  char id[3] = {};
  if (mapped != nullptr) {
    id[0] = mapped[0];
    id[1] = mapped[1];
  } else if (arg.size() == 2) {
    id[0] = arg[0];
    id[1] = arg[1];
  } else {
    std::println(stderr, "tput: unknown capability '{}'", arg);
    return 1;
  }

  if (std::strcmp(id, "co") == 0 || std::strcmp(id, "li") == 0) {
    bool cols = id[0] == 'c';
    if (auto dim = winsize_dim(cols)) {
      std::println("{}", *dim);
      return 0;
    }
    int n = tgetnum(id);
    if (n < 0) {
      return 1;
    }
    std::println("{}", n);
    return 0;
  }

  if (int flag = tgetflag(id); flag) {
    return 0;
  }
  if (int num = tgetnum(id); num >= 0) {
    std::println("{}", num);
    return 0;
  }

  char area[1024];
  char* ap = area;
  char* str = tgetstr(id, &ap);
  if (str == nullptr) {
    std::println(stderr, "tput: no capability '{}'", arg);
    return 1;
  }

  if (std::strcmp(id, "cm") == 0) {
    if (argc < 4) {
      std::println(stderr, "usage: tput cup ROW COL");
      return 1;
    }
    int row = std::atoi(argv[2]);
    int col = std::atoi(argv[3]);
    str = tgoto(str, col, row);
  }

  tputs(str, 1, outc);
  return 0;
}
