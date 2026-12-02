/*
 * Interactive line editor for /bin/sh: history, Tab completion, colored PS1.
 */
#include "sh.h"

#include <dirent.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using daveos::sh::Shell;
using daveos::sh::History;

namespace {

constexpr char kReset[] = "\033[0m";
constexpr char kBlue[] = "\033[1;34m";
constexpr char kGreen[] = "\033[1;32m";
constexpr char kCyan[] = "\033[1;36m";
constexpr char kMagenta[] = "\033[1;35m";

std::string g_prompt;
int g_prompt_cols = 2;

History& Hist() { return Shell::get().history(); }

struct BuiltPrompt {
  std::string text;
  int cols = 0;
};

bool is_word_char_end(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '|' ||
         c == '&' || c == '<' || c == '>';
}

BuiltPrompt expand_ps1(const std::string& ps1) {
  BuiltPrompt out;
  bool hidden = false;
  for (size_t i = 0; i < ps1.size();) {
    if (ps1[i] != '\\' || i + 1 >= ps1.size()) {
      out.text.push_back(ps1[i]);
      if (!hidden) {
        out.cols++;
      }
      i++;
      continue;
    }
    char e = ps1[i + 1];
    i += 2;
    if (e == '[') {
      hidden = true;
      continue;
    }
    if (e == ']') {
      hidden = false;
      continue;
    }
    if (e == '\\') {
      out.text.push_back('\\');
      if (!hidden) {
        out.cols++;
      }
      continue;
    }
    if (e == 'e') {
      out.text.push_back('\033');
      continue;
    }
    if (e == 'n') {
      out.text.push_back('\n');
      if (!hidden) {
        out.cols = 0;
      }
      continue;
    }
    std::string ins;
    if (e == 'u') {
      ins = sh_get_var("USER");
      if (ins.empty()) {
        ins = "user";
      }
    } else if (e == 'h' || e == 'H') {
      ins = sh_get_var("HOSTNAME");
      if (ins.empty()) {
        ins = "daveos";
      }
      if (e == 'h') {
        size_t dot = ins.find('.');
        if (dot != std::string::npos) {
          ins.resize(dot);
        }
      }
    } else if (e == 'w' || e == 'W') {
      std::string cwd = sh_get_var("PWD");
      if (cwd.empty()) {
        cwd = "/";
      }
      std::string home = sh_get_var("HOME");
      if (!home.empty() && cwd.compare(0, home.size(), home) == 0 &&
          (cwd.size() == home.size() || cwd[home.size()] == '/')) {
        cwd = "~" + cwd.substr(home.size());
      }
      if (e == 'W') {
        if (cwd == "~" || cwd == "/") {
          ins = cwd;
        } else {
          size_t slash = cwd.rfind('/');
          ins = slash == std::string::npos ? cwd : cwd.substr(slash + 1);
          if (ins.empty()) {
            ins = "/";
          }
        }
      } else {
        ins = cwd;
      }
    } else if (e == 's') {
      ins = "sh";
    } else if (e == '$') {
      ins = geteuid() == 0 ? "#" : "$";
    } else {
      ins.push_back(e);
    }
    out.text += ins;
    if (!hidden) {
      out.cols += static_cast<int>(ins.size());
    }
  }
  return out;
}

void prepare_prompt(bool secondary) {
  if (secondary) {
    g_prompt = std::string(kBlue) + "> " + kReset;
    g_prompt_cols = 2;
    return;
  }
  std::string ps1 = sh_get_var("PS1");
  if (ps1.empty()) {
    ps1 = "\\$ ";
  }
  BuiltPrompt b = expand_ps1(ps1);
  g_prompt = std::move(b.text);
  g_prompt_cols = b.cols;
}

int read_byte() {
  unsigned char c = 0;
  ssize_t n = read(0, &c, 1);
  if (n <= 0) {
    return -1;
  }
  return c;
}

int read_byte_wait(int ms) {
  pollfd pfd{};
  pfd.fd = 0;
  pfd.events = POLLIN;
  if (poll(&pfd, 1, ms) <= 0) {
    return -1;
  }
  return read_byte();
}

int term_cols() {
  winsize ws{};
  if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
    return ws.ws_col;
  }
  return 80;
}

void write_all_stdout(const std::string& s) {
  const char* p = s.data();
  size_t left = s.size();
  while (left > 0) {
    ssize_t n = write(1, p, left);
    if (n <= 0) {
      break;
    }
    p += n;
    left -= static_cast<size_t>(n);
  }
}

struct Edit {
  std::string buf;
  size_t cursor = 0;
  size_t cursor_row = 0; /* 0-based row offset from prompt start */
  int hist_i = -1;
  std::string draft;
  std::string last_comp;
  size_t last_comp_cursor = static_cast<size_t>(-1);

  void move_to_end_row() {
    size_t cols = static_cast<size_t>(term_cols());
    size_t end_row = (static_cast<size_t>(g_prompt_cols) + buf.size()) / cols;
    if (end_row > cursor_row) {
      char seq[32];
      std::snprintf(seq, sizeof(seq), "\033[%zuB", end_row - cursor_row);
      sh_outs(seq);
      cursor_row = end_row;
    }
  }

  void redraw() {
    size_t cols = static_cast<size_t>(term_cols());
    size_t start_cols = static_cast<size_t>(g_prompt_cols);
    size_t end_total = start_cols + buf.size();
    size_t end_row = end_total / cols;
    size_t end_col = end_total % cols;
    size_t cur_total = start_cols + cursor;
    size_t cur_row = cur_total / cols;
    size_t cur_col = cur_total % cols;

    std::string out;
    out.reserve(g_prompt.size() + buf.size() + 64);
    if (cursor_row > 0) {
      char seq[32];
      std::snprintf(seq, sizeof(seq), "\033[%zuA", cursor_row);
      out += seq;
    }
    out.push_back('\r');
    out += g_prompt;
    out += buf;
    /* Resolve pending-wrap (xenl) at the exact right margin on all terminals. */
    if (end_total > 0 && end_col == 0) {
      out += " \r";
    }
    out += "\033[J";
    if (cursor < buf.size()) {
      if (end_row > cur_row) {
        char seq[32];
        std::snprintf(seq, sizeof(seq), "\033[%zuA", end_row - cur_row);
        out += seq;
      }
      out.push_back('\r');
      if (cur_col > 0) {
        char seq[32];
        std::snprintf(seq, sizeof(seq), "\033[%zuC", cur_col);
        out += seq;
      }
    }
    write_all_stdout(out);
    cursor_row = cur_row;
  }

  void insert(char c) {
    if (cursor == buf.size()) {
      buf.push_back(c);
      cursor++;
      size_t cols = static_cast<size_t>(term_cols());
      size_t end_total = static_cast<size_t>(g_prompt_cols) + buf.size();
      if (end_total % cols == 0) {
        std::string out;
        out.push_back(c);
        out += " \r\033[J";
        write_all_stdout(out);
      } else {
        sh_outc(c);
      }
      cursor_row = end_total / cols;
      return;
    }
    buf.insert(cursor, 1, c);
    cursor++;
    redraw();
  }

  void move_home() { cursor = 0; }
  void move_end() { cursor = buf.size(); }

  void move_left() {
    if (cursor > 0) {
      cursor--;
    }
  }

  void move_right() {
    if (cursor < buf.size()) {
      cursor++;
    }
  }

  void backspace() {
    if (cursor == 0) {
      return;
    }
    cursor--;
    buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(cursor));
  }

  void delete_at() {
    if (cursor >= buf.size()) {
      return;
    }
    buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(cursor));
  }

  void kill_to_end() { buf.resize(cursor); }

  void kill_to_start() {
    buf.erase(0, cursor);
    cursor = 0;
  }

  void kill_word() {
    if (cursor == 0) {
      return;
    }
    size_t i = cursor;
    while (i > 0 && (buf[i - 1] == ' ' || buf[i - 1] == '\t')) {
      i--;
    }
    while (i > 0 && buf[i - 1] != ' ' && buf[i - 1] != '\t') {
      i--;
    }
    buf.erase(i, cursor - i);
    cursor = i;
  }

  void load_hist(const std::string& h) {
    buf.clear();
    for (char c : h) {
      if (c == '\n') {
        buf += "; ";
      } else {
        buf.push_back(c);
      }
    }
    cursor = buf.size();
  }

  void hist_up() {
    if (Hist().lines().empty()) {
      return;
    }
    if (hist_i < 0) {
      draft = buf;
      hist_i = static_cast<int>(Hist().lines().size());
    }
    if (hist_i == 0) {
      return;
    }
    hist_i--;
    load_hist(Hist().lines()[static_cast<size_t>(hist_i)]);
  }

  void hist_down() {
    if (hist_i < 0) {
      return;
    }
    hist_i++;
    if (hist_i >= static_cast<int>(Hist().lines().size())) {
      hist_i = -1;
      buf = draft;
      cursor = buf.size();
      return;
    }
    load_hist(Hist().lines()[static_cast<size_t>(hist_i)]);
  }
};

size_t word_start_at(const std::string& buf, size_t cursor) {
  size_t i = cursor;
  while (i > 0 && !is_word_char_end(buf[i - 1])) {
    i--;
  }
  return i;
}

bool command_position(const std::string& buf, size_t word_start) {
  size_t i = word_start;
  while (i > 0 && (buf[i - 1] == ' ' || buf[i - 1] == '\t')) {
    i--;
  }
  if (i == 0) {
    return true;
  }
  char c = buf[i - 1];
  return c == ';' || c == '|' || c == '&' || c == '\n';
}

std::string common_prefix(const std::vector<std::string>& names) {
  if (names.empty()) {
    return {};
  }
  std::string p = names[0];
  for (size_t i = 1; i < names.size(); i++) {
    size_t n = 0;
    size_t lim = std::min(p.size(), names[i].size());
    while (n < lim && p[n] == names[i][n]) {
      n++;
    }
    p.resize(n);
  }
  return p;
}

struct Comp {
  std::string insert;
  std::string show;
  int color = 0; /* 0 plain, 1 dir, 2 exec, 3 link */
};

void add_unique(std::vector<Comp>& out, Comp c) {
  for (const Comp& e : out) {
    if (e.insert == c.insert) {
      return;
    }
  }
  out.push_back(std::move(c));
}

void complete_commands(const std::string& prefix, std::vector<Comp>& out) {
  std::vector<std::string> names;
  sh_list_builtins(names);
  sh_list_aliases(names);
  sh_list_functions(names);
  for (const std::string& n : names) {
    if (n == ":") {
      continue;
    }
    if (n.compare(0, prefix.size(), prefix) == 0) {
      Comp c;
      c.insert = n;
      c.show = n;
      if (sh_is_builtin(n)) {
        c.color = 0;
      } else if (sh_is_function(n)) {
        c.color = 3;
        c.show = n;
      } else {
        c.color = 0;
      }
      std::string alias;
      if (sh_lookup_alias(n, &alias)) {
        c.color = 0;
      }
      add_unique(out, std::move(c));
    }
  }
  std::string path = sh_get_var("PATH");
  size_t i = 0;
  while (i <= path.size()) {
    size_t j = path.find(':', i);
    if (j == std::string::npos) {
      j = path.size();
    }
    std::string dir = path.substr(i, j - i);
    if (dir.empty()) {
      dir = ".";
    }
    DIR* d = opendir(dir.c_str());
    if (d != nullptr) {
      while (dirent* de = readdir(d)) {
        std::string name = de->d_name;
        if (name.empty() || name[0] == '.') {
          continue;
        }
        if (name.compare(0, prefix.size(), prefix) != 0) {
          continue;
        }
        std::string full = dir.back() == '/' ? dir + name : dir + "/" + name;
        if (access(full.c_str(), X_OK) != 0) {
          continue;
        }
        struct stat st{};
        if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
          continue;
        }
        Comp c;
        c.insert = name;
        c.show = name;
        c.color = 2;
        add_unique(out, std::move(c));
      }
      closedir(d);
    }
    if (j == path.size()) {
      break;
    }
    i = j + 1;
  }
  std::sort(out.begin(), out.end(),
            [](const Comp& a, const Comp& b) { return a.insert < b.insert; });
}

void complete_files(const std::string& word, std::vector<Comp>& out) {
  std::string dir;
  std::string base;
  size_t slash = word.rfind('/');
  if (slash == std::string::npos) {
    base = word;
  } else {
    dir = word.substr(0, slash + 1);
    base = word.substr(slash + 1);
  }
  std::string open_dir = dir.empty() ? "." : dir;
  DIR* d = opendir(open_dir.c_str());
  if (d == nullptr) {
    return;
  }
  while (dirent* de = readdir(d)) {
    std::string name = de->d_name;
    if (name == "." || name == "..") {
      continue;
    }
    if (name[0] == '.' && (base.empty() || base[0] != '.')) {
      continue;
    }
    if (name.compare(0, base.size(), base) != 0) {
      continue;
    }
    std::string full = dir + name;
    std::string look = dir.empty() ? name : full;
    struct stat st{};
    bool is_dir = false;
    bool is_link = false;
    bool is_exec = false;
    if (lstat(look.c_str(), &st) == 0) {
      is_link = S_ISLNK(st.st_mode);
      struct stat st2{};
      if (stat(look.c_str(), &st2) == 0) {
        is_dir = S_ISDIR(st2.st_mode);
        is_exec = !is_dir && (st2.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
      }
    }
    Comp c;
    c.insert = dir + name;
    c.show = name;
    if (is_dir) {
      c.color = 1;
      c.show += "/";
    } else if (is_link) {
      c.color = 3;
    } else if (is_exec) {
      c.color = 2;
    }
    out.push_back(std::move(c));
  }
  closedir(d);
  std::sort(out.begin(), out.end(),
            [](const Comp& a, const Comp& b) { return a.insert < b.insert; });
}

void paint_match(const Comp& c, int width) {
  const char* col = nullptr;
  if (c.color == 1) {
    col = kBlue;
  } else if (c.color == 2) {
    col = kGreen;
  } else if (c.color == 3) {
    col = kCyan;
  } else if (sh_is_function(c.insert)) {
    col = kMagenta;
  }
  if (col != nullptr) {
    sh_outs(col);
  }
  sh_outs(c.show.c_str());
  if (col != nullptr) {
    sh_outs(kReset);
  }
  int pad = width - static_cast<int>(c.show.size());
  while (pad-- > 0) {
    sh_outc(' ');
  }
}

void show_matches(const std::vector<Comp>& ms) {
  sh_outc('\n');
  int cols = term_cols();
  int width = 1;
  for (const Comp& c : ms) {
    width = std::max(width, static_cast<int>(c.show.size()) + 2);
  }
  int ncol = std::max(1, cols / width);
  for (size_t i = 0; i < ms.size(); i++) {
    paint_match(ms[i], width);
    if ((static_cast<int>(i) + 1) % ncol == 0) {
      sh_outc('\n');
    }
  }
  if (ms.size() % static_cast<size_t>(ncol) != 0) {
    sh_outc('\n');
  }
}

void complete(Edit& ed) {
  size_t ws = word_start_at(ed.buf, ed.cursor);
  std::string prefix = ed.buf.substr(ws, ed.cursor - ws);
  bool cmd = command_position(ed.buf, ws) && prefix.find('/') == std::string::npos;
  std::vector<Comp> ms;
  if (cmd) {
    complete_commands(prefix, ms);
  } else {
    complete_files(prefix, ms);
  }
  if (ms.empty()) {
    sh_outc('\a');
    return;
  }
  std::vector<std::string> inserts;
  inserts.reserve(ms.size());
  for (const Comp& c : ms) {
    inserts.push_back(c.insert);
  }
  std::string cp = common_prefix(inserts);
  bool grew = cp.size() > prefix.size();
  if (grew) {
    ed.buf.replace(ws, prefix.size(), cp);
    ed.cursor = ws + cp.size();
    prefix = cp;
  }
  if (ms.size() == 1) {
    bool dir = ms[0].color == 1;
    if (dir) {
      if (ed.buf.empty() || ed.cursor == 0 || ed.buf[ed.cursor - 1] != '/') {
        ed.buf.insert(ed.cursor, 1, '/');
        ed.cursor++;
      }
    } else {
      bool boundary = ed.cursor == ed.buf.size() || is_word_char_end(ed.buf[ed.cursor]);
      if (boundary && (ed.cursor == ed.buf.size() || ed.buf[ed.cursor] != ' ')) {
        ed.buf.insert(ed.cursor, 1, ' ');
        ed.cursor++;
      }
    }
    ed.last_comp.clear();
    return;
  }
  if (!grew && ed.last_comp == ed.buf && ed.last_comp_cursor == ed.cursor) {
    ed.move_to_end_row();
    show_matches(ms);
    ed.cursor_row = 0;
  }
  ed.last_comp = ed.buf;
  ed.last_comp_cursor = ed.cursor;
}

std::string csi_tail() {
  std::string seq;
  for (;;) {
    int d = read_byte_wait(80);
    if (d < 0) {
      break;
    }
    seq.push_back(static_cast<char>(d));
    if (d >= 0x40 && d <= 0x7e) {
      break;
    }
  }
  return seq;
}

}  // namespace

namespace daveos::sh {

void History::add(const std::string& line) {
  if (line.empty()) {
    return;
  }
  if (!lines_.empty() && lines_.back() == line) {
    return;
  }
  lines_.push_back(line);
  if (static_cast<int>(lines_.size()) > kMax) {
    lines_.erase(lines_.begin());
  }
}

void History::show() const {
  for (size_t i = 0; i < lines_.size(); i++) {
    std::string row = std::to_string(i + 1);
    while (row.size() < 5) {
      row.insert(0, 1, ' ');
    }
    row += "  ";
    for (char c : lines_[i]) {
      row.push_back(c == '\n' ? ' ' : c);
    }
    row.push_back('\n');
    sh_outs(row.c_str());
  }
}

bool History::expand(const std::string& in, std::string& out) const {
  out.clear();
  bool changed = false;
  bool sq = false;
  bool dq = false;
  for (size_t i = 0; i < in.size();) {
    char c = in[i];
    if (!dq && c == '\'') {
      sq = !sq;
      out.push_back(c);
      i++;
      continue;
    }
    if (!sq && c == '"') {
      dq = !dq;
      out.push_back(c);
      i++;
      continue;
    }
    bool at_word = i == 0 || in[i - 1] == ' ' || in[i - 1] == '\t' ||
                   in[i - 1] == '\n' || in[i - 1] == ';' || in[i - 1] == '|' ||
                   in[i - 1] == '&';
    if (!sq && at_word && c == '!' && i + 1 < in.size() && in[i + 1] != '=') {
      if (in[i + 1] == '!') {
        if (!lines_.empty()) {
          out += lines_.back();
          changed = true;
          i += 2;
          continue;
        }
      } else if (in[i + 1] >= '0' && in[i + 1] <= '9') {
        size_t j = i + 1;
        int n = 0;
        while (j < in.size() && in[j] >= '0' && in[j] <= '9') {
          n = n * 10 + (in[j] - '0');
          j++;
        }
        if (n >= 1 && n <= static_cast<int>(lines_.size())) {
          out += lines_[static_cast<size_t>(n - 1)];
          changed = true;
          i = j;
          continue;
        }
      } else if ((in[i + 1] >= 'A' && in[i + 1] <= 'Z') ||
                 (in[i + 1] >= 'a' && in[i + 1] <= 'z') || in[i + 1] == '_') {
        size_t j = i + 1;
        while (j < in.size() &&
               !(in[j] == ' ' || in[j] == '\t' || in[j] == '\n' || in[j] == ';' ||
                 in[j] == '|' || in[j] == '&' || in[j] == '<' || in[j] == '>') &&
                   in[j] != '!') {
          j++;
        }
        std::string pre = in.substr(i + 1, j - (i + 1));
        bool found = false;
        for (size_t h = lines_.size(); h-- > 0;) {
          if (lines_[h].compare(0, pre.size(), pre) == 0) {
            out += lines_[h];
            changed = true;
            i = j;
            found = true;
            break;
          }
        }
        if (found) {
          continue;
        }
      }
    }
    out.push_back(c);
    i++;
  }
  return changed;
}

}  // namespace daveos::sh

void sh_history_add(const std::string& line) {
  daveos::sh::Shell::get().history().add(line);
}

void sh_history_clear() { daveos::sh::Shell::get().history().clear(); }

void sh_history_show() { daveos::sh::Shell::get().history().show(); }

bool sh_history_expand(const std::string& in, std::string& out) {
  return daveos::sh::Shell::get().history().expand(in, out);
}

int sh_edit_line(std::string& line, bool secondary) {
  prepare_prompt(secondary);
  Edit ed;
  ed.redraw();
  for (;;) {
    int c = read_byte();
    if (c < 0) {
      return ed.buf.empty() ? -1 : 0;
    }
    if (c == '\r' || c == '\n') {
      ed.move_to_end_row();
      sh_outc('\n');
      line = ed.buf;
      return 0;
    }
    if (c == 0x03) {
      ed.move_to_end_row();
      sh_outs("^C\n");
      line.clear();
      return 1;
    }
    if (c == 0x04) {
      if (ed.buf.empty()) {
        return -1;
      }
      ed.delete_at();
      ed.redraw();
      continue;
    }
    if (c == 0x7f || c == 0x08) {
      ed.backspace();
      ed.redraw();
      continue;
    }
    if (c == 0x01) {
      ed.move_home();
      ed.redraw();
      continue;
    }
    if (c == 0x05) {
      ed.move_end();
      ed.redraw();
      continue;
    }
    if (c == 0x02) {
      ed.move_left();
      ed.redraw();
      continue;
    }
    if (c == 0x06) {
      ed.move_right();
      ed.redraw();
      continue;
    }
    if (c == 0x0b) {
      ed.kill_to_end();
      ed.redraw();
      continue;
    }
    if (c == 0x15) {
      ed.kill_to_start();
      ed.redraw();
      continue;
    }
    if (c == 0x17) {
      ed.kill_word();
      ed.redraw();
      continue;
    }
    if (c == 0x0c) {
      sh_outs("\033[2J\033[H");
      ed.cursor_row = 0;
      ed.redraw();
      continue;
    }
    if (c == 0x10) {
      ed.hist_up();
      ed.redraw();
      continue;
    }
    if (c == 0x0e) {
      ed.hist_down();
      ed.redraw();
      continue;
    }
    if (c == '\t') {
      complete(ed);
      ed.redraw();
      continue;
    }
    if (c == 0x1b) {
      int n = read_byte_wait(80);
      if (n < 0) {
        continue;
      }
      if (n == '[') {
        std::string seq = csi_tail();
        bool handled = true;
        if (seq == "A") {
          ed.hist_up();
        } else if (seq == "B") {
          ed.hist_down();
        } else if (seq == "C") {
          ed.move_right();
        } else if (seq == "D") {
          ed.move_left();
        } else if (seq == "H" || seq == "1~" || seq == "7~") {
          ed.move_home();
        } else if (seq == "F" || seq == "4~" || seq == "8~") {
          ed.move_end();
        } else if (seq == "3~") {
          ed.delete_at();
        } else {
          handled = false;
        }
        if (handled) {
          ed.redraw();
        }
        continue;
      }
      if (n == 'O') {
        int d = read_byte_wait(80);
        if (d == 'H') {
          ed.move_home();
          ed.redraw();
        } else if (d == 'F') {
          ed.move_end();
          ed.redraw();
        }
        continue;
      }
      continue;
    }
    if (c < 0x20) {
      continue;
    }
    if (ed.buf.size() >= 4096) {
      continue;
    }
    ed.insert(static_cast<char>(c));
  }
}
