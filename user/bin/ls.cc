/*
 * /bin/ls — portable DaveOS userland (C++26).
 *
 * Usage: ls [-aAdFhlRrStC1] [--color[=WHEN]] [path...]
 *
 * Default (tty): multi-column table sized to the terminal width
 * (TIOCGWINSZ / COLUMNS), with file-type colors. -1 forces one name
 * per line; -l is long form; non-tty stdout is one-per-line without color
 * (unless --color=always).
 */
#include <dirent.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

bool g_long = false;
bool g_one = false; /* -1: force one name per line */
bool g_all = false;
bool g_almost = false;
bool g_dir_as_file = false;
bool g_classify = false;
bool g_time_sort = false;  /* -t */
bool g_size_sort = false;  /* -S */
bool g_reverse = false;    /* -r */
bool g_recursive = false;  /* -R */
bool g_human = false;      /* -h: human-readable sizes in -l */

enum class ColorMode { Never, Auto, Always };
ColorMode g_color = ColorMode::Auto;

/* ANSI SGR sequences matching common GNU ls defaults (no LS_COLORS yet). */
constexpr std::string_view kReset = "\033[0m";
constexpr std::string_view kDir = "\033[01;34m";     /* bold blue */
constexpr std::string_view kLink = "\033[01;36m";    /* bold cyan */
constexpr std::string_view kExec = "\033[01;32m";    /* bold green */
constexpr std::string_view kFifo = "\033[40;33m";    /* yellow on black */
constexpr std::string_view kSock = "\033[01;35m";    /* bold magenta */
constexpr std::string_view kBlk = "\033[40;33;01m";  /* bold yellow on black */
constexpr std::string_view kChr = "\033[40;33;01m";
constexpr std::string_view kOrphan = "\033[40;31;01m"; /* broken symlink */
constexpr std::string_view kArchive = "\033[01;31m"; /* bold red */
constexpr std::string_view kSetuid = "\033[37;41m";
constexpr std::string_view kSetgid = "\033[30;43m";
constexpr std::string_view kStickyOtherWrite = "\033[30;42m";
constexpr std::string_view kOtherWrite = "\033[34;42m";
constexpr std::string_view kSticky = "\033[37;44m";

bool color_enabled() {
  if (g_color == ColorMode::Never) {
    return false;
  }
  if (g_color == ColorMode::Always) {
    return true;
  }
  return isatty(STDOUT_FILENO) != 0;
}

bool needs_stat() {
  return g_long || g_classify || g_time_sort || g_size_sort || color_enabled();
}

bool is_archive_name(std::string_view name) {
  static constexpr std::string_view kExts[] = {
      ".tar", ".tgz", ".arc", ".arj", ".taz", ".lha", ".lz4", ".lzh",
      ".lzma", ".tlz", ".txz", ".tzo", ".t7z", ".zip", ".z",   ".dz",
      ".gz",  ".lrz", ".lz",  ".lzo", ".xz",  ".zst", ".tzst", ".bz2",
      ".bz",  ".tbz", ".tbz2", ".tz", ".deb", ".rpm", ".jar",  ".war",
      ".ear", ".sar", ".rar", ".alz", ".ace", ".zoo", ".cpio", ".7z",
      ".rz",  ".cab", ".wim", ".swm", ".dwm", ".esd", ".iso",
  };
  for (std::string_view ext : kExts) {
    if (name.size() >= ext.size() &&
        name.compare(name.size() - ext.size(), ext.size(), ext) == 0) {
      return true;
    }
  }
  return false;
}

std::string_view color_for(mode_t mode, const char* name, bool link_ok) {
  if (S_ISLNK(mode)) {
    return link_ok ? kLink : kOrphan;
  }
  if (S_ISDIR(mode)) {
    if ((mode & S_ISVTX) != 0 && (mode & S_IWOTH) != 0) {
      return kStickyOtherWrite;
    }
    if ((mode & S_IWOTH) != 0) {
      return kOtherWrite;
    }
    if ((mode & S_ISVTX) != 0) {
      return kSticky;
    }
    return kDir;
  }
  if (S_ISFIFO(mode)) {
    return kFifo;
  }
  if (S_ISSOCK(mode)) {
    return kSock;
  }
  if (S_ISBLK(mode)) {
    return kBlk;
  }
  if (S_ISCHR(mode)) {
    return kChr;
  }
  if (S_ISREG(mode)) {
    if ((mode & S_ISUID) != 0) {
      return kSetuid;
    }
    if ((mode & S_ISGID) != 0) {
      return kSetgid;
    }
    if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0) {
      return kExec;
    }
    if (name != nullptr && is_archive_name(name)) {
      return kArchive;
    }
  }
  return {};
}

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
  if ((mode & S_ISUID) != 0) {
    out[3] = (mode & S_IXUSR) ? 's' : 'S';
  }
  if ((mode & S_ISGID) != 0) {
    out[6] = (mode & S_IXGRP) ? 's' : 'S';
  }
  if ((mode & S_ISVTX) != 0) {
    out[9] = (mode & S_IXOTH) ? 't' : 'T';
  }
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

bool link_target_exists(const char* path) {
  struct stat st{};
  return stat(path, &st) == 0;
}

/* Visible name (classify suffix) plus optional color wraps. */
struct Painted {
  std::string text; /* may include ANSI escapes */
  size_t width = 0; /* printable columns */
};

Painted paint_name(const char* name, mode_t mode, const char* full_path) {
  Painted p;
  p.text = name;
  if (g_classify) {
    char c = classify_char(mode);
    if (c != '\0') {
      p.text.push_back(c);
    }
  }
  p.width = p.text.size();
  if (!color_enabled()) {
    return p;
  }
  bool link_ok = true;
  if (S_ISLNK(mode) && full_path != nullptr) {
    link_ok = link_target_exists(full_path);
  }
  std::string_view seq = color_for(mode, name, link_ok);
  if (seq.empty()) {
    return p;
  }
  p.text = std::format("{}{}{}", seq, p.text, kReset);
  return p;
}

std::string id_name(bool user, uint64_t id) {
  if (user) {
    if (struct passwd* pw = getpwuid(static_cast<uid_t>(id)); pw != nullptr) {
      return pw->pw_name;
    }
  } else if (struct group* gr = getgrgid(static_cast<gid_t>(id));
             gr != nullptr) {
    return gr->gr_name;
  }
  return std::format("{}", id);
}

/* GNU/BSD ls -l: "Mon DD HH:MM" within ~6 months, else "Mon DD  YYYY". */
std::string format_mtime(time_t mtime) {
  time_t now = time(nullptr);
  tm broken{};
  if (localtime_r(&mtime, &broken) == nullptr) {
    return std::format("{}", static_cast<unsigned long long>(mtime));
  }
  constexpr time_t kHalfYear = 182 * 24 * 60 * 60;
  char buf[32];
  const char* fmt =
      (mtime > now + 60 * 60 || (now > mtime && now - mtime > kHalfYear))
          ? "%b %e  %Y"
          : "%b %e %H:%M";
  if (strftime(buf, sizeof(buf), fmt, &broken) == 0) {
    return std::format("{}", static_cast<unsigned long long>(mtime));
  }
  return buf;
}

std::string format_size(uint64_t size) {
  if (!g_human) {
    return std::format("{:>8}", size);
  }
  if (size < 1024ull) {
    return std::format("{:>7}B", size);
  }
  /* Integer KiB/MiB/... with one decimal when the whole part is < 10. */
  static constexpr char kUnits[] = {'K', 'M', 'G', 'T', 'P'};
  uint64_t whole = size;
  uint64_t rem = 0;
  int u = -1;
  while (whole >= 1024ull && u + 1 < static_cast<int>(sizeof(kUnits))) {
    rem = whole % 1024ull;
    whole /= 1024ull;
    ++u;
  }
  unsigned tenths = static_cast<unsigned>((rem * 10ull + 512ull) / 1024ull);
  if (tenths >= 10) {
    ++whole;
    tenths = 0;
  }
  if (whole >= 10ull || tenths == 0) {
    return std::format("{:>6}{}", whole, kUnits[u]);
  }
  return std::format("{:>4}.{}{}", whole, tenths, kUnits[u]);
}

std::string symlink_arrow(const char* path) {
  char buf[1024];
  ssize_t n = readlink(path, buf, sizeof(buf) - 1);
  if (n < 0) {
    return {};
  }
  buf[n] = '\0';
  return std::format(" -> {}", buf);
}

void print_long(const char* path, const char* display, const struct stat& st) {
  Painted name = paint_name(display, st.st_mode, path);
  if (S_ISLNK(st.st_mode)) {
    name.text += symlink_arrow(path);
  }
  std::println("{} {:>3} {:<8} {:<8} {} {} {}", mode_string(st.st_mode),
               static_cast<unsigned long long>(st.st_nlink),
               id_name(true, st.st_uid), id_name(false, st.st_gid),
               format_size(static_cast<uint64_t>(st.st_size)),
               format_mtime(static_cast<time_t>(st.st_mtime)), name.text);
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
 * Down-then-across columns (GNU ls -C). Width ignores ANSI escapes so
 * colored names still align.
 */
void print_columns(const std::vector<Painted>& names) {
  if (names.empty()) {
    return;
  }
  int width = term_width();
  if (width <= 0) {
    for (const Painted& n : names) {
      std::println("{}", n.text);
    }
    return;
  }

  size_t max_len = 0;
  for (const Painted& n : names) {
    if (n.width > max_len) {
      max_len = n.width;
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
        size_t pad = col_width > names[i].width ? col_width - names[i].width : 0;
        std::print("{}{}", names[i].text, std::string(pad, ' '));
      } else {
        std::print("{}", names[i].text);
      }
    }
    std::println();
  }
}

struct Ent {
  std::string name;
  struct stat st{};
  bool have_stat = false;
};

void sort_ents(std::vector<Ent>& ents) {
  auto cmp = [](const Ent& a, const Ent& b) {
    if (g_time_sort) {
      if (a.st.st_mtime != b.st.st_mtime) {
        return a.st.st_mtime > b.st.st_mtime; /* newest first */
      }
    } else if (g_size_sort) {
      if (a.st.st_size != b.st.st_size) {
        return a.st.st_size > b.st.st_size; /* largest first */
      }
    }
    return a.name < b.name;
  };
  std::sort(ents.begin(), ents.end(), cmp);
  if (g_reverse) {
    std::reverse(ents.begin(), ents.end());
  }
}

int list_dir(const std::string& path, std::vector<std::string>* subdirs) {
  DIR* dir = opendir(path.c_str());
  if (dir == nullptr) {
    std::println("ls: cannot open directory '{}'", path);
    return 1;
  }

  std::vector<Ent> ents;
  int status = 0;
  const bool do_stat = needs_stat();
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
    std::string full = join_path(path, dent->d_name);
    if (do_stat || g_recursive) {
      if (lstat(full.c_str(), &e.st) != 0) {
        std::println("ls: cannot access '{}'", full);
        status = 1;
        std::memset(&e.st, 0, sizeof(e.st));
      } else {
        e.have_stat = true;
      }
    }
    if (g_recursive && e.have_stat && S_ISDIR(e.st.st_mode) &&
        !(e.name == "." || e.name == "..") && subdirs != nullptr) {
      subdirs->push_back(full);
    }
    ents.push_back(std::move(e));
  }
  closedir(dir);

  sort_ents(ents);

  if (g_long) {
    for (const Ent& e : ents) {
      std::string full = join_path(path, e.name.c_str());
      print_long(full.c_str(), e.name.c_str(), e.st);
    }
  } else {
    std::vector<Painted> names;
    names.reserve(ents.size());
    for (const Ent& e : ents) {
      std::string full = join_path(path, e.name.c_str());
      names.push_back(paint_name(e.name.c_str(), e.st.st_mode, full.c_str()));
    }
    print_columns(names);
  }
  return status;
}

int list_tree(const std::string& path, bool print_header) {
  if (print_header) {
    std::println("{}:", path);
  }
  std::vector<std::string> subdirs;
  int status = list_dir(path, g_recursive ? &subdirs : nullptr);
  if (!g_recursive) {
    return status;
  }
  std::sort(subdirs.begin(), subdirs.end());
  if (g_reverse) {
    std::reverse(subdirs.begin(), subdirs.end());
  }
  for (const std::string& sub : subdirs) {
    std::println();
    status |= list_tree(sub, true);
  }
  return status;
}

int list_one(const std::string& path, bool print_header) {
  struct stat st{};
  /*
   * GNU ls: command-line symlinks are followed when deciding whether to
   * list a directory (so `ls /proc/self` shows the pid dir). -d keeps the
   * symlink itself via lstat.
   */
  if (g_dir_as_file) {
    if (lstat(path.c_str(), &st) != 0) {
      std::println("ls: cannot access '{}'", path);
      return 1;
    }
  } else if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
    return list_tree(path, print_header);
  } else if (lstat(path.c_str(), &st) != 0) {
    std::println("ls: cannot access '{}'", path);
    return 1;
  }

  if (g_long) {
    print_long(path.c_str(), path.c_str(), st);
  } else {
    print_columns({paint_name(path.c_str(), st.st_mode, path.c_str())});
  }
  return 0;
}

void usage() {
  std::println("usage: ls [-aAdFhlRrStC1] [--color[=WHEN]] [file...]");
  std::println("  -a  all entries          -A  almost all (no . / ..)");
  std::println("  -d  list dirs as files   -F  classify (*/@|=)");
  std::println("  -l  long format          -h  human-readable sizes (with -l)");
  std::println("  -1  one per line         -C  multi-column (default on tty)");
  std::println("  -t  sort by mtime        -S  sort by size");
  std::println("  -r  reverse sort         -R  recursive");
  std::println("  --color[=never|always|auto]  (default: auto)");
}

bool parse_color_when(const char* when) {
  if (when == nullptr || when[0] == '\0' || std::strcmp(when, "auto") == 0) {
    g_color = ColorMode::Auto;
    return true;
  }
  if (std::strcmp(when, "always") == 0 || std::strcmp(when, "yes") == 0 ||
      std::strcmp(when, "force") == 0) {
    g_color = ColorMode::Always;
    return true;
  }
  if (std::strcmp(when, "never") == 0 || std::strcmp(when, "no") == 0 ||
      std::strcmp(when, "none") == 0) {
    g_color = ColorMode::Never;
    return true;
  }
  return false;
}

/* Apply one argv token as a short/long option. Returns false on error. */
bool apply_option(const char* arg) {
  const char* opt = arg + 1;
  if (opt[0] == '-' && opt[1] != '\0') {
    if (std::strcmp(arg, "--help") == 0) {
      usage();
      std::exit(0);
    }
    if (std::strncmp(arg, "--color", 7) == 0) {
      const char* when = nullptr;
      if (arg[7] == '=') {
        when = arg + 8;
      } else if (arg[7] == '\0') {
        when = "always";
      } else {
        std::println("ls: unrecognized option '{}'", arg);
        usage();
        return false;
      }
      if (!parse_color_when(when)) {
        std::println("ls: invalid argument '{}' for --color", when);
        return false;
      }
      return true;
    }
    std::println("ls: unrecognized option '{}'", arg);
    usage();
    return false;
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
      case 't':
        g_time_sort = true;
        g_size_sort = false;
        break;
      case 'S':
        g_size_sort = true;
        g_time_sort = false;
        break;
      case 'r':
        g_reverse = true;
        break;
      case 'R':
        g_recursive = true;
        break;
      case 'h':
        g_human = true;
        break;
      case 'G':
        /* BSD: colorize (same as --color=always). */
        g_color = ColorMode::Always;
        break;
      default:
        std::println("ls: invalid option -- {}", *opt);
        usage();
        return false;
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  /*
   * GNU ls: options may appear before or after operands. `--` stops option
   * scanning; a lone `-` is a path (stdin synonym on some systems — treat as
   * path name).
   */
  std::vector<const char*> paths;
  bool options_done = false;
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    if (!options_done && a[0] == '-' && a[1] != '\0') {
      if (std::strcmp(a, "--") == 0) {
        options_done = true;
        continue;
      }
      if (!apply_option(a)) {
        return 1;
      }
      continue;
    }
    paths.push_back(a);
  }

  int status = 0;
  int npaths = static_cast<int>(paths.size());
  if (npaths <= 0) {
    status |= list_one(".", false);
  } else {
    /* Separate files from directories like GNU ls when multiple args. */
    std::vector<Ent> files;
    std::vector<std::string> dirs;
    for (const char* path : paths) {
      Ent e;
      e.name = path;
      /*
       * GNU ls follows command-line directory symlinks unless -d.
       * Classify with stat so /proc/self lands in dirs, not files.
       */
      if (!g_dir_as_file && stat(path, &e.st) == 0 && S_ISDIR(e.st.st_mode)) {
        dirs.push_back(path);
        continue;
      }
      if (lstat(path, &e.st) != 0) {
        std::println("ls: cannot access '{}'", path);
        status = 1;
        continue;
      }
      e.have_stat = true;
      files.push_back(std::move(e));
    }
    sort_ents(files);
    if (!files.empty()) {
      if (g_long) {
        for (const Ent& e : files) {
          print_long(e.name.c_str(), e.name.c_str(), e.st);
        }
      } else {
        std::vector<Painted> names;
        names.reserve(files.size());
        for (const Ent& e : files) {
          names.push_back(
              paint_name(e.name.c_str(), e.st.st_mode, e.name.c_str()));
        }
        print_columns(names);
      }
    }
    if (g_reverse) {
      std::reverse(dirs.begin(), dirs.end());
    } else {
      std::sort(dirs.begin(), dirs.end());
    }
    bool first_dir = files.empty();
    for (const std::string& d : dirs) {
      if (!first_dir) {
        std::println();
      }
      first_dir = false;
      status |= list_one(d, npaths > 1 || g_recursive);
    }
  }
  return status != 0 ? 1 : 0;
}
