/*
 * /bin/ls — portable DaveOS userland (C++).
 *
 * Usage: ls [-aAdFlC1] [path...]
 *
 * Default (tty): multi-column table sized to the terminal width
 * (TIOCGWINSZ / COLUMNS). -1 forces one name per line; -l is long form;
 * non-tty stdout is always one-per-line.
 */
#include <dirent.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <vector>

namespace {

bool g_long = false;
bool g_one = false; /* -1: force one name per line */
bool g_all = false;
bool g_almost = false;
bool g_dir_as_file = false;
bool g_classify = false;

std::string mode_string(mode_t mode) {
  char out[11];
  if (S_ISDIR(mode)) {
    out[0] = 'd';
  } else if (S_ISLNK(mode)) {
    out[0] = 'l';
  } else if (S_ISCHR(mode)) {
    out[0] = 'c';
  } else if (S_ISBLK(mode)) {
    out[0] = 'b';
  } else if (S_ISFIFO(mode)) {
    out[0] = 'p';
  } else if (S_ISSOCK(mode)) {
    out[0] = 's';
  } else {
    out[0] = '-';
  }
  out[1] = (mode & S_IRUSR) ? 'r' : '-';
  out[2] = (mode & S_IWUSR) ? 'w' : '-';
  out[3] = (mode & S_IXUSR) ? 'x' : '-';
  out[4] = (mode & S_IRGRP) ? 'r' : '-';
  out[5] = (mode & S_IWGRP) ? 'w' : '-';
  out[6] = (mode & S_IXGRP) ? 'x' : '-';
  out[7] = (mode & S_IROTH) ? 'r' : '-';
  out[8] = (mode & S_IWOTH) ? 'w' : '-';
  out[9] = (mode & S_IXOTH) ? 'x' : '-';
  out[10] = '\0';
  return out;
}

char classify_char(mode_t mode) {
  if (S_ISDIR(mode)) {
    return '/';
  }
  if (S_ISLNK(mode)) {
    return '@';
  }
  if (S_ISFIFO(mode)) {
    return '|';
  }
  if (S_ISSOCK(mode)) {
    return '=';
  }
  if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0) {
    return '*';
  }
  return '\0';
}

std::string join_path(const std::string& dir, const char* name) {
  if (dir.empty() || dir.back() == '/') {
    return dir + name;
  }
  return std::format("{}/{}", dir, name);
}

bool show_name(const char* name) {
  if (name[0] != '.') {
    return true;
  }
  if (g_all) {
    return true;
  }
  if (g_almost) {
    return !(name[0] == '.' &&
             (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')));
  }
  return false;
}

std::string display_name(const char* name, mode_t mode) {
  if (!g_classify) {
    return name;
  }
  char c = classify_char(mode);
  if (c == '\0') {
    return name;
  }
  return std::format("{}{}", name, c);
}

void print_long(const char* display, const struct stat& st) {
  std::println("{} {:3} 0 0 {:8} {} {}", mode_string(st.st_mode),
               static_cast<unsigned long long>(st.st_nlink),
               static_cast<unsigned long long>(st.st_size),
               static_cast<unsigned long long>(st.st_mtime),
               display_name(display, st.st_mode));
}

bool wait_input(int timeout_ms) {
  pollfd pfd{};
  pfd.fd = STDIN_FILENO;
  pfd.events = POLLIN;
  return poll(&pfd, 1, timeout_ms) > 0;
}

int read_byte() {
  unsigned char c = 0;
  ssize_t n = read(STDIN_FILENO, &c, 1);
  return n == 1 ? static_cast<int>(c) : -1;
}

/* Read ESC [ … until |end|. Returns length or -1; non-CSI first byte is lost. */
int read_csi_report(char* buf, size_t cap, char end) {
  if (!wait_input(150)) {
    return -1;
  }
  int b = read_byte();
  if (b != '\033') {
    return -1;
  }
  if (!wait_input(100) || read_byte() != '[') {
    return -1;
  }
  size_t n = 0;
  while (n + 1 < cap) {
    if (!wait_input(100)) {
      return -1;
    }
    b = read_byte();
    if (b < 0) {
      return -1;
    }
    buf[n++] = static_cast<char>(b);
    if (b == end) {
      buf[n] = '\0';
      return static_cast<int>(n);
    }
  }
  return -1;
}

/*
 * QEMU virtio-console has no F_SIZE, so TIOCGWINSZ stays 80x24. Probe the
 * host terminal like vi: CSI 18 t, then cursor-position at 999;999.
 */
bool probe_ansi_winsize(int* rows_out, int* cols_out) {
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    return false;
  }
  int rows = 0;
  int cols = 0;
  char buf[48];

  static const char req18[] = "\033[18t";
  if (write(STDOUT_FILENO, req18, sizeof(req18) - 1) ==
          static_cast<ssize_t>(sizeof(req18) - 1) &&
      read_csi_report(buf, sizeof(buf), 't') > 0 && buf[0] == '8' &&
      buf[1] == ';') {
    rows = static_cast<int>(std::atoi(buf + 2));
    if (const char* semi = std::strchr(buf + 2, ';'); semi != nullptr) {
      cols = static_cast<int>(std::atoi(semi + 1));
    }
  }

  if (rows < 5 || cols < 20) {
    static const char req6n[] = "\033[s\033[999;999H\033[6n";
    static const char restore[] = "\033[u";
    if (write(STDOUT_FILENO, req6n, sizeof(req6n) - 1) ==
            static_cast<ssize_t>(sizeof(req6n) - 1) &&
        read_csi_report(buf, sizeof(buf), 'R') > 0) {
      rows = static_cast<int>(std::atoi(buf));
      if (const char* semi = std::strchr(buf, ';'); semi != nullptr) {
        cols = static_cast<int>(std::atoi(semi + 1));
      }
      (void)write(STDOUT_FILENO, restore, sizeof(restore) - 1);
    }
  }

  if (rows < 5 || cols < 20) {
    return false;
  }
  *rows_out = rows;
  *cols_out = cols;
  return true;
}

/* 0 ⇒ treat as non-tty / force single column. */
int term_width() {
  if (g_one || !isatty(STDOUT_FILENO)) {
    return 0;
  }
  if (const char* env = getenv("COLUMNS"); env != nullptr && env[0] != '\0') {
    char* end = nullptr;
    long v = strtol(env, &end, 10);
    if (end != env && v >= 1 && v <= 10000) {
      return static_cast<int>(v);
    }
  }

  /* Prefer a live ANSI probe over the virtio-console 80-col default. */
  int ansi_rows = 0;
  int ansi_cols = 0;
  if (probe_ansi_winsize(&ansi_rows, &ansi_cols)) {
    winsize ws{};
    ws.ws_row = static_cast<unsigned short>(ansi_rows);
    ws.ws_col = static_cast<unsigned short>(ansi_cols);
    (void)ioctl(STDOUT_FILENO, TIOCSWINSZ, &ws);
    return ansi_cols;
  }

  winsize ws{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
    return static_cast<int>(ws.ws_col);
  }
  return 80;
}

/*
 * Down-then-across columns (GNU ls -C): name[c * nrows + r].
 * Column pitch is max_name + 2 spaces; last cell in a row is unpadded.
 */
void print_columns(const std::vector<std::string>& names) {
  if (names.empty()) {
    return;
  }
  int width = term_width();
  if (width <= 0) {
    for (const std::string& n : names) {
      std::println("{}", n);
    }
    return;
  }

  size_t max_len = 0;
  for (const std::string& n : names) {
    if (n.size() > max_len) {
      max_len = n.size();
    }
  }
  size_t col_width = max_len + 2;
  if (col_width < 1) {
    col_width = 1;
  }
  size_t ncols = static_cast<size_t>(width) / col_width;
  if (ncols < 1) {
    ncols = 1;
  }
  if (ncols > names.size()) {
    ncols = names.size();
  }
  size_t nrows = (names.size() + ncols - 1) / ncols;

  for (size_t r = 0; r < nrows; r++) {
    for (size_t c = 0; c < ncols; c++) {
      size_t i = c * nrows + r;
      if (i >= names.size()) {
        continue;
      }
      bool more = false;
      for (size_t cc = c + 1; cc < ncols; cc++) {
        if (cc * nrows + r < names.size()) {
          more = true;
          break;
        }
      }
      if (more) {
        std::print("{:<{}}", names[i], col_width);
      } else {
        std::print("{}", names[i]);
      }
    }
    std::println();
  }
}

struct Ent {
  std::string name;
  struct stat st{};
};

int list_dir(const std::string& path) {
  DIR* dir = opendir(path.c_str());
  if (dir == nullptr) {
    std::println("ls: cannot open directory '{}'", path);
    return 1;
  }

  std::vector<Ent> ents;
  int status = 0;
  for (;;) {
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      break;
    }
    if (!show_name(dent->d_name)) {
      continue;
    }
    Ent e;
    e.name = dent->d_name;
    if (g_long || g_classify) {
      std::string full = join_path(path, dent->d_name);
      if (lstat(full.c_str(), &e.st) != 0) {
        std::println("ls: cannot access '{}'", full);
        status = 1;
        std::memset(&e.st, 0, sizeof(e.st));
      }
    }
    ents.push_back(std::move(e));
  }
  closedir(dir);

  std::sort(ents.begin(), ents.end(),
            [](const Ent& a, const Ent& b) { return a.name < b.name; });
  if (g_long) {
    for (const Ent& e : ents) {
      print_long(e.name.c_str(), e.st);
    }
  } else {
    std::vector<std::string> names;
    names.reserve(ents.size());
    for (const Ent& e : ents) {
      names.push_back(display_name(e.name.c_str(), e.st.st_mode));
    }
    print_columns(names);
  }
  return status;
}

int list_one(const std::string& path, bool print_header) {
  struct stat st{};
  if (lstat(path.c_str(), &st) != 0) {
    std::println("ls: cannot access '{}'", path);
    return 1;
  }

  if (!S_ISDIR(st.st_mode) || g_dir_as_file) {
    if (g_long) {
      print_long(path.c_str(), st);
    } else {
      print_columns({display_name(path.c_str(), st.st_mode)});
    }
    return 0;
  }

  if (print_header) {
    std::println("{}:", path);
  }
  return list_dir(path);
}

void usage() { std::println("usage: ls [-aAdFlC1] [file...]"); }

}  // namespace

int main(int argc, char** argv) {
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
    const char* opt = argv[argi] + 1;
    if (opt[0] == '-' && opt[1] == '\0') {
      argi++;
      break;
    }
    if (opt[0] == '-' && opt[1] != '\0') {
      std::println("ls: unrecognized option");
      usage();
      return 1;
    }
    for (; *opt != '\0'; opt++) {
      switch (*opt) {
        case 'l':
          g_long = true;
          g_one = false;
          break;
        case '1':
          g_long = false;
          g_one = true;
          break;
        case 'C':
          g_long = false;
          g_one = false;
          break;
        case 'a':
          g_all = true;
          g_almost = false;
          break;
        case 'A':
          g_almost = true;
          break;
        case 'd':
          g_dir_as_file = true;
          break;
        case 'F':
          g_classify = true;
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println("ls: invalid option -- {}", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  int status = 0;
  int npaths = argc - argi;
  if (npaths <= 0) {
    status |= list_one(".", false);
  } else {
    for (int i = argi; i < argc; i++) {
      if (npaths > 1 && i > argi) {
        std::println();
      }
      status |= list_one(argv[i], npaths > 1);
    }
  }
  return status != 0 ? 1 : 0;
}
