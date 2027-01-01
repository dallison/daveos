/*
 * /bin/sh — Bourne-like shell for DaveOS (no GPL code).
 *
 * Interactive editing (history, Tab completion, colored PS1) is in sh_edit.cc.
 * Tab uses a `complete` spec for the current command when one is registered.
 * if/while/for/functions live in sh_script.cc. This file is the executor:
 * words, expansion, pipelines, redirections, and builtins.
 *
 * A login shell (argv[0] starts with '-', or -l/--login) reads /etc/profile
 * and then $HOME/.profile before running anything. Missing files are skipped.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sh.h"

using daveos::sh::Shell;
using daveos::sh::Var;
using daveos::sh::Job;
using daveos::sh::SavedVar;
using daveos::sh::Flow;
using daveos::sh::CompSpec;

Shell& S() { return Shell::get(); }

namespace {

constexpr size_t kLineMax = 4096;
constexpr size_t kPipeMax = 8;
constexpr size_t kArgMax = 512;
constexpr size_t kNameMax = 64;
constexpr size_t kValMax = 1 << 20;

enum TokKind {
  TOK_WORD = 1,
  TOK_PIPE,
  TOK_ANDAND, /* && */
  TOK_OROR,   /* || */
  TOK_AMP,    /* & */
  TOK_LT,
  TOK_GT,
  TOK_GTGT,
  TOK_DUP,     /* >& */
  TOK_AMPGT,   /* &> */
  TOK_AMPGTGT, /* &>> */
  TOK_SEMI,
  TOK_END
};

struct Tok {
  int kind = TOK_END;
  std::string text;
};

struct Redir {
  int kind = 0; /* TOK_LT / TOK_GT / TOK_GTGT / TOK_DUP / TOK_AMPGT */
  int fd = -1;
  std::string path;
};

struct Cmd {
  std::vector<std::string> args;
  std::vector<Redir> redirs;
  std::vector<std::pair<std::string, std::string>> assigns;
};

struct Pipeline {
  std::vector<Cmd> cmds;
};

/* One pipeline in a && / || list; join_op is how we reached it (0 = first). */
struct ListElem {
  Pipeline pl;
  int join_op = 0; /* 0, TOK_ANDAND, or TOK_OROR */
};

struct CmdList {
  std::vector<ListElem> elems;
  bool background = false;
};




/* A pipe may accept only part of a write. Finish the buffer so a newline
 * is not dropped when stdout is the SSH session pipe. */
void write_all(int fd, const char* s, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, s, n);
    if (w < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      return;
    }
    if (w == 0) {
      return;
    }
    s += w;
    n -= static_cast<size_t>(w);
  }
}

/* Interactive echo must bypass stdio buffering (stdout is line-buffered). */
void outs(const char* s) {
  if (s == nullptr || *s == '\0') {
    return;
  }
  write_all(1, s, std::strlen(s));
}

void outc(char c) { write_all(1, &c, 1); }

void out_err(const char* s) {
  if (s == nullptr) {
    return;
  }
  write_all(2, s, std::strlen(s));
}

void out_err(const std::string& s) {
  if (!s.empty()) {
    write_all(2, s.data(), s.size());
  }
}

template <class... Args>
void errf(std::format_string<Args...> fmt, Args&&... args) {
  out_err(std::format(fmt, static_cast<Args&&>(args)...));
}

/* A foreground child killed by a signal. SIGINT is the ^C the terminal
 * already showed; every other signal is reported on stderr so the shell
 * does not silently return to the prompt. */
void report_child_signal(int st) {
  if (!WIFSIGNALED(st)) {
    return;
  }
  int sig = WTERMSIG(st);
  if (sig == SIGINT) {
    return;
  }
  errf("{}\n", strsignal(sig));
}

bool is_name_start(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool is_name_char(char c) {
  return is_name_start(c) || (c >= '0' && c <= '9');
}

void rebuild_environ() {
  S().env_storage.clear();
  S().envp.clear();
  for (const auto& kv : S().vars) {
    if (!kv.second.exported) {
      continue;
    }
    S().env_storage.push_back(std::format("{}={}", kv.first, kv.second.value));
  }
  S().envp.reserve(S().env_storage.size() + 1);
  for (std::string& s : S().env_storage) {
    S().envp.push_back(s.data());
  }
  S().envp.push_back(nullptr);
  environ = S().envp.data();
}

int set_var(const std::string& name, const std::string& value, bool export_it) {
  if (name.empty() || name.size() >= kNameMax || value.size() >= kValMax) {
    return -1;
  }
  Var& v = S().vars[name];
  v.value = value;
  if (export_it) {
    v.exported = true;
  }
  rebuild_environ();
  return 0;
}

void unset_var(const std::string& name) {
  if (S().vars.erase(name) != 0) {
    rebuild_environ();
  }
}

void append_var(std::string& out, const std::string& name) {
  if (name == "?") {
    out += std::format("{}", S().status() < 0 ? 0 : S().status());
    return;
  }
  if (name == "$") {
    out += std::format("{}", static_cast<unsigned>(getpid()));
    return;
  }
  if (name == "0") {
    out += S().arg0();
    return;
  }
  if (name == "#") {
    out += std::format("{}", S().pos.size());
    return;
  }
  if (name == "@" || name == "*") {
    for (size_t i = 0; i < S().pos.size(); i++) {
      if (i > 0) {
        out.push_back(' ');
      }
      const std::string& a = S().pos[i];
      for (size_t j = 0; j < a.size(); j++) {
        out.push_back(a[j]);
      }
    }
    return;
  }
  if (!name.empty() && name[0] >= '0' && name[0] <= '9') {
    int n = 0;
    for (char c : name) {
      if (c < '0' || c > '9') {
        return;
      }
      n = n * 10 + (c - '0');
    }
    if (n <= 0 || static_cast<size_t>(n) > S().pos.size()) {
      return;
    }
    const std::string& a = S().pos[static_cast<size_t>(n - 1)];
    for (size_t j = 0; j < a.size(); j++) {
      out.push_back(a[j]);
    }
    return;
  }
  auto it = S().vars.find(name);
  if (it == S().vars.end()) {
    return;
  }
  const std::string& v = it->second.value;
  for (size_t i = 0; i < v.size(); i++) {
    out.push_back(v[i]);
  }
}

std::string get_var(const std::string& name) {
  std::string out;
  append_var(out, name);
  return out;
}

long to_long(const std::string& s) {
  if (s.empty()) {
    return 0;
  }
  const char* p = s.c_str();
  bool neg = false;
  if (*p == '+' || *p == '-') {
    neg = *p == '-';
    p++;
  }
  long v = 0;
  while (*p >= '0' && *p <= '9') {
    v = v * 10 + (*p - '0');
    p++;
  }
  return neg ? -v : v;
}

struct Arith {
  const char* p = nullptr;
  bool ok = true;
  void skip() {
    while (*p == ' ' || *p == '\t' || *p == '\n') {
      p++;
    }
  }
  long assign();
  long or_e();
  long and_e();
  long bor_e();
  long bxor_e();
  long band_e();
  long eq_e();
  long rel_e();
  long shift_e();
  long add_e();
  long mul_e();
  long unary();
  long primary();
};

long Arith::assign() {
  skip();
  const char* save = p;
  if (is_name_start(*p)) {
    std::string name;
    while (is_name_char(*p)) {
      name.push_back(*p++);
    }
    skip();
    if (*p == '=' && p[1] != '=') {
      p++;
      long v = assign();
      if (ok) {
        (void)set_var(name, std::format("{}", v), false);
      }
      return v;
    }
    p = save;
  }
  return or_e();
}

long Arith::or_e() {
  long v = and_e();
  for (;;) {
    skip();
    if (p[0] == '|' && p[1] == '|') {
      p += 2;
      long r = and_e();
      v = (v != 0 || r != 0) ? 1 : 0;
    } else {
      break;
    }
  }
  return v;
}

long Arith::and_e() {
  long v = bor_e();
  for (;;) {
    skip();
    if (p[0] == '&' && p[1] == '&') {
      p += 2;
      long r = bor_e();
      v = (v != 0 && r != 0) ? 1 : 0;
    } else {
      break;
    }
  }
  return v;
}

long Arith::bor_e() {
  long v = bxor_e();
  for (;;) {
    skip();
    if (*p == '|' && p[1] != '|') {
      p++;
      v = v | bxor_e();
    } else {
      break;
    }
  }
  return v;
}

long Arith::bxor_e() {
  long v = band_e();
  for (;;) {
    skip();
    if (*p == '^') {
      p++;
      v = v ^ band_e();
    } else {
      break;
    }
  }
  return v;
}

long Arith::band_e() {
  long v = eq_e();
  for (;;) {
    skip();
    if (*p == '&' && p[1] != '&') {
      p++;
      v = v & eq_e();
    } else {
      break;
    }
  }
  return v;
}

long Arith::eq_e() {
  long v = rel_e();
  for (;;) {
    skip();
    if (p[0] == '=' && p[1] == '=') {
      p += 2;
      v = v == rel_e() ? 1 : 0;
    } else if (p[0] == '!' && p[1] == '=') {
      p += 2;
      v = v != rel_e() ? 1 : 0;
    } else {
      break;
    }
  }
  return v;
}

long Arith::rel_e() {
  long v = shift_e();
  for (;;) {
    skip();
    if (p[0] == '<' && p[1] == '=') {
      p += 2;
      v = v <= shift_e() ? 1 : 0;
    } else if (p[0] == '>' && p[1] == '=') {
      p += 2;
      v = v >= shift_e() ? 1 : 0;
    } else if (*p == '<') {
      p++;
      v = v < shift_e() ? 1 : 0;
    } else if (*p == '>') {
      p++;
      v = v > shift_e() ? 1 : 0;
    } else {
      break;
    }
  }
  return v;
}

long Arith::shift_e() {
  long v = add_e();
  for (;;) {
    skip();
    if (p[0] == '<' && p[1] == '<') {
      p += 2;
      v = v << add_e();
    } else if (p[0] == '>' && p[1] == '>') {
      p += 2;
      v = v >> add_e();
    } else {
      break;
    }
  }
  return v;
}

long Arith::add_e() {
  long v = mul_e();
  for (;;) {
    skip();
    if (*p == '+') {
      p++;
      v += mul_e();
    } else if (*p == '-') {
      p++;
      v -= mul_e();
    } else {
      break;
    }
  }
  return v;
}

long Arith::mul_e() {
  long v = unary();
  for (;;) {
    skip();
    if (*p == '*') {
      p++;
      v *= unary();
    } else if (*p == '/') {
      p++;
      long r = unary();
      if (r == 0) {
        ok = false;
        return 0;
      }
      v /= r;
    } else if (*p == '%') {
      p++;
      long r = unary();
      if (r == 0) {
        ok = false;
        return 0;
      }
      v %= r;
    } else {
      break;
    }
  }
  return v;
}

long Arith::unary() {
  skip();
  if (*p == '+') {
    p++;
    return unary();
  }
  if (*p == '-') {
    p++;
    return -unary();
  }
  if (*p == '!') {
    p++;
    return unary() != 0 ? 0 : 1;
  }
  if (*p == '~') {
    p++;
    return ~unary();
  }
  if (*p >= '0' && *p <= '9') {
    long v = 0;
    while (*p >= '0' && *p <= '9') {
      v = v * 10 + (*p - '0');
      p++;
    }
    return v;
  }
  return primary();
}

long Arith::primary() {
  skip();
  if (*p == '(') {
    p++;
    long v = assign();
    skip();
    if (*p == ')') {
      p++;
    } else {
      ok = false;
    }
    return v;
  }
  if (*p == '$') {
    p++;
  }
  if (is_name_start(*p)) {
    std::string name;
    while (is_name_char(*p)) {
      name.push_back(*p++);
    }
    return to_long(get_var(name));
  }
  ok = false;
  return 0;
}

long arith_eval(const char* s, bool* ok) {
  Arith a;
  a.p = s;
  long v = a.assign();
  a.skip();
  if (*a.p != '\0') {
    a.ok = false;
  }
  if (ok != nullptr) {
    *ok = a.ok;
  }
  return a.ok ? v : 0;
}

void take_dollar(const char*& p, std::string& out) {
  p++;
  if (*p == '\0') {
    out.push_back('$');
    return;
  }
  if (*p == '(') {
    p++;
    if (*p == '(') {
      p++;
      const char* start = p;
      int depth = 1;
      while (*p != '\0' && depth > 0) {
        if (*p == '(') {
          depth++;
        } else if (*p == ')') {
          depth--;
        }
        if (depth == 0) {
          break;
        }
        p++;
      }
      std::string expr(start, p);
      if (*p == ')') {
        p++;
      }
      if (*p == ')') {
        p++;
      }
      bool ok = true;
      out += std::format("{}", arith_eval(expr.c_str(), &ok));
      return;
    }
    const char* start = p;
    int depth = 1;
    while (*p != '\0' && depth > 0) {
      if (*p == '\'') {
        p++;
        while (*p != '\0' && *p != '\'') {
          p++;
        }
        if (*p == '\'') {
          p++;
        }
        continue;
      }
      if (*p == '"') {
        p++;
        while (*p != '\0' && *p != '"') {
          if (*p == '\\' && p[1] != '\0') {
            p += 2;
          } else {
            p++;
          }
        }
        if (*p == '"') {
          p++;
        }
        continue;
      }
      if (*p == '(') {
        depth++;
      } else if (*p == ')') {
        depth--;
      }
      if (depth == 0) {
        break;
      }
      p++;
    }
    std::string cmd(start, p);
    if (*p == ')') {
      p++;
    }
    std::string cap = sh_capture(cmd);
    for (size_t i = 0; i < cap.size(); i++) {
      out.push_back(cap[i]);
    }
    return;
  }
  std::string name;
  if (*p == '{') {
    p++;
    while (*p != '\0' && *p != '}') {
      name.push_back(*p++);
    }
    if (*p == '}') {
      p++;
    }
  } else if (*p == '?' || *p == '$' || *p == '#' || *p == '@' || *p == '*') {
    name.push_back(*p++);
  } else if (*p >= '0' && *p <= '9') {
    name.push_back(*p++);
  } else if (is_name_start(*p)) {
    while (is_name_char(*p)) {
      name.push_back(*p++);
    }
  } else {
    out.push_back('$');
    return;
  }
  append_var(out, name);
}

std::string expand_word(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size();) {
    if (in[i] == '`') {
      i++;
      std::string cmd;
      while (i < in.size() && in[i] != '`') {
        if (in[i] == '\\' && i + 1 < in.size()) {
          cmd.push_back(in[++i]);
          i++;
          continue;
        }
        cmd.push_back(in[i++]);
      }
      if (i < in.size() && in[i] == '`') {
        i++;
      }
      out += sh_capture(cmd);
      continue;
    }
    if (in[i] != '$') {
      out.push_back(in[i++]);
      continue;
    }
    const char* p = in.c_str() + i;
    const char* start = p;
    take_dollar(p, out);
    i += static_cast<size_t>(p - start);
  }
  return out;
}

int read_line(char* buf, size_t cap) {
  size_t n = 0;
  for (;;) {
    char c = 0;
    ssize_t r = read(0, &c, 1);
    if (r < 0) {
      return -1;
    }
    if (r == 0) {
      return n == 0 ? -1 : (int)n;
    }
    if (c == '\n') {
      write_all(1, "\n", 1);
      buf[n] = '\0';
      return (int)n;
    }
    if (c == 0x04 && n == 0) {
      return -1;
    }
    if (c == 0x7f || c == 0x08) {
      if (n > 0) {
        n--;
        outs("\b \b");
      }
      continue;
    }
    if (c < 0x20) {
      continue;
    }
    if (n + 1 >= cap) {
      continue;
    }
    buf[n++] = c;
    write_all(1, &c, 1);
  }
}

std::string ifs_value() {
  auto it = S().vars.find("IFS");
  std::string out;
  if (it == S().vars.end()) {
    out.push_back(' ');
    out.push_back('\t');
    out.push_back('\n');
    return out;
  }
  const std::string& v = it->second.value;
  for (size_t i = 0; i < v.size(); i++) {
    out.push_back(v[i]);
  }
  return out;
}

std::vector<std::string> ifs_split(const std::string& s) {
  std::string ifs = ifs_value();
  std::vector<std::string> out;
  if (ifs.empty()) {
    out.push_back(s);
    return out;
  }
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && ifs.find(s[i]) != std::string::npos) {
      i++;
    }
    if (i >= s.size()) {
      break;
    }
    size_t j = i;
    while (j < s.size() && ifs.find(s[j]) == std::string::npos) {
      j++;
    }
    std::string field;
    for (size_t k = i; k < j; k++) {
      field.push_back(s[k]);
    }
    out.push_back(std::move(field));
    i = j;
  }
  return out;
}

bool class_has(std::string_view cls, char c) {
  bool neg = false;
  size_t i = 1;
  if (i < cls.size() && (cls[i] == '!' || cls[i] == '^')) {
    neg = true;
    i++;
  }
  bool any = false;
  while (i + 1 < cls.size()) {
    if (i + 3 < cls.size() && cls[i + 1] == '-' && cls[i + 2] != ']') {
      if (c >= cls[i] && c <= cls[i + 2]) {
        any = true;
      }
      i += 3;
    } else {
      if (cls[i] == c) {
        any = true;
      }
      i++;
    }
  }
  return neg ? !any : any;
}

bool glob_match_at(std::string_view pat, size_t pi, std::string_view name,
                   size_t ni) {
  while (pi < pat.size()) {
    if (pat[pi] == '*') {
      while (pi < pat.size() && pat[pi] == '*') {
        pi++;
      }
      if (pi == pat.size()) {
        return true;
      }
      for (size_t k = ni; k <= name.size(); k++) {
        if (glob_match_at(pat, pi, name, k)) {
          return true;
        }
      }
      return false;
    }
    if (ni >= name.size()) {
      return false;
    }
    if (pat[pi] == '?') {
      pi++;
      ni++;
      continue;
    }
    if (pat[pi] == '[') {
      size_t close = pat.find(']', pi + 1);
      if (close == std::string_view::npos) {
        if (pat[pi] != name[ni]) {
          return false;
        }
        pi++;
        ni++;
        continue;
      }
      if (!class_has(pat.substr(pi, close - pi + 1), name[ni])) {
        return false;
      }
      pi = close + 1;
      ni++;
      continue;
    }
    if (pat[pi] != name[ni]) {
      return false;
    }
    pi++;
    ni++;
  }
  return ni == name.size();
}

bool has_glob(const std::string& w) {
  for (size_t i = 0; i < w.size(); i++) {
    if (w[i] == '*' || w[i] == '?') {
      return true;
    }
    if (w[i] == '[' && w.find(']', i + 1) != std::string::npos) {
      return true;
    }
  }
  return false;
}

std::string gjoin(bool abs, const std::string& prefix, const std::string& name) {
  if (prefix.empty()) {
    return abs ? "/" + name : name;
  }
  if (prefix == "/") {
    return "/" + name;
  }
  return prefix + "/" + name;
}

void glob_rec(bool abs, const std::string& prefix, std::string_view pat,
              std::vector<std::string>& out) {
  if (pat.empty()) {
    return;
  }
  size_t slash = pat.find('/');
  std::string comp(slash == std::string_view::npos ? pat : pat.substr(0, slash));
  std::string_view rest =
      slash == std::string_view::npos ? std::string_view{} : pat.substr(slash + 1);
  bool trail_dir = slash != std::string_view::npos && rest.empty();
  if (!has_glob(comp)) {
    std::string next = gjoin(abs, prefix, comp);
    if (rest.empty()) {
      struct stat st{};
      if (lstat(next.c_str(), &st) == 0) {
        if (trail_dir && !S_ISDIR(st.st_mode)) {
          return;
        }
        out.push_back(trail_dir ? next + "/" : next);
      }
    } else {
      struct stat st{};
      if (stat(next.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        glob_rec(abs, next, rest, out);
      }
    }
    return;
  }
  std::string dir = prefix.empty() ? (abs ? "/" : ".") : prefix;
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) {
    return;
  }
  while (dirent* de = readdir(d)) {
    std::string name = de->d_name;
    if (name == "." || name == "..") {
      continue;
    }
    if (!name.empty() && name[0] == '.' && (comp.empty() || comp[0] != '.')) {
      continue;
    }
    if (!glob_match_at(comp, 0, name, 0)) {
      continue;
    }
    std::string next = gjoin(abs, prefix, name);
    if (!rest.empty()) {
      struct stat st{};
      if (stat(next.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        glob_rec(abs, next, rest, out);
      }
    } else if (trail_dir) {
      struct stat st{};
      if (stat(next.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        out.push_back(next + "/");
      }
    } else {
      out.push_back(next);
    }
  }
  closedir(d);
}

std::vector<std::string> glob_expand(const std::string& pat) {
  std::vector<std::string> out;
  if (!pat.empty() && pat[0] == '/') {
    glob_rec(true, "", std::string_view(pat).substr(1), out);
  } else {
    glob_rec(false, "", pat, out);
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::string tilde_expand(const std::string& w) {
  if (w.empty() || w[0] != '~') {
    return w;
  }
  if (w.size() == 1 || w[1] == '/') {
    std::string home = get_var("HOME");
    if (home.empty()) {
      home = "/";
    }
    return home + w.substr(1);
  }
  size_t slash = w.find('/');
  std::string user = slash == std::string::npos ? w.substr(1) : w.substr(1, slash - 1);
  struct passwd* pw = getpwnam(user.c_str());
  if (pw == nullptr || pw->pw_dir == nullptr) {
    return w;
  }
  std::string rest = slash == std::string::npos ? "" : w.substr(slash);
  return std::string(pw->pw_dir) + rest;
}

bool word_stop(char c) {
  return c == '\0' || c == ' ' || c == '\t' || c == '|' || c == ';' || c == '<' ||
         c == '>' || c == '&' || c == '\n';
}

struct Built {
  std::string text;
  bool quoted = false;
  bool subst = false;
};

Built build_word(const char*& p) {
  Built b;
  std::string text;
  while (!word_stop(*p)) {
    if ((*p == '{' || *p == '}') && text.empty() && !b.quoted) {
      text.push_back(*p++);
      break;
    }
    if (*p == '\'') {
      b.quoted = true;
      p++;
      while (*p != '\0' && *p != '\'') {
        text.push_back(*p++);
      }
      if (*p == '\'') {
        p++;
      }
      continue;
    }
    if (*p == '"') {
      b.quoted = true;
      p++;
      std::string piece;
      while (*p != '\0' && *p != '"') {
        if (*p == '\\' && p[1] != '\0') {
          p++;
          piece.push_back(*p++);
          continue;
        }
        piece.push_back(*p++);
      }
      if (*p == '"') {
        p++;
      }
      if (piece.find('$') != std::string::npos ||
          piece.find('`') != std::string::npos) {
        b.subst = true;
      }
      text += expand_word(piece);
      continue;
    }
    if (*p == '\\' && p[1] != '\0') {
      p++;
      text.push_back(*p++);
      continue;
    }
    if (*p == '`') {
      p++;
      std::string cmd;
      while (*p != '\0' && *p != '`') {
        if (*p == '\\' && p[1] != '\0') {
          p++;
          cmd.push_back(*p++);
          continue;
        }
        cmd.push_back(*p++);
      }
      if (*p == '`') {
        p++;
      }
      text += sh_capture(cmd);
      b.subst = true;
      continue;
    }
    if (*p == '$') {
      take_dollar(p, text);
      b.subst = true;
      continue;
    }
    text.push_back(*p++);
  }
  b.text.swap(text);
  return b;
}

void push_word(std::vector<Tok>& toks, const std::string& w) {
  if (static_cast<int>(toks.size()) >= static_cast<int>(kArgMax)) {
    return;
  }
  Tok t;
  t.kind = TOK_WORD;
  t.text = w;
  toks.push_back(std::move(t));
}

void emit_glob(std::vector<Tok>& toks, const std::string& w, bool can_glob) {
  if (can_glob && !S().noglob() && has_glob(w)) {
    std::vector<std::string> m = glob_expand(w);
    if (!m.empty()) {
      for (const std::string& x : m) {
        push_word(toks, x);
      }
      return;
    }
  }
  push_word(toks, w);
}

void emit_built(std::vector<Tok>& toks, Built b) {
  if (!b.quoted) {
    b.text = tilde_expand(b.text);
  }
  if (b.subst && !b.quoted) {
    /* Bind the split result to a named local. DaveCC currently destroys a
     * prvalue vector<string> too early in `for (auto& x : ifs_split(...))`,
     * which frees heap string buffers while the loop still reads them. */
    std::vector<std::string> fields = ifs_split(b.text);
    for (size_t i = 0; i < fields.size(); i++) {
      emit_glob(toks, fields[i], true);
    }
    return;
  }
  if (b.text.empty() && !b.quoted) {
    return;
  }
  emit_glob(toks, b.text, !b.quoted);
}

void emit_params(std::vector<Tok>& toks, bool split_each) {
  if (!split_each) {
    for (const std::string& a : S().pos) {
      push_word(toks, a);
    }
    return;
  }
  for (size_t ai = 0; ai < S().pos.size(); ai++) {
    std::vector<std::string> fields = ifs_split(S().pos[ai]);
    for (size_t i = 0; i < fields.size(); i++) {
      emit_glob(toks, fields[i], true);
    }
  }
}

int tokenize(const char* line, std::vector<Tok>& toks) {
  toks.clear();
  const char* p = line;
  while (*p != '\0') {
    while (*p == ' ' || *p == '\t') {
      p++;
    }
    if (*p == '\0') {
      break;
    }
    if (*p == '#') {
      break;
    }
    if (*p == '|') {
      if (p[1] == '|') {
        toks.push_back({TOK_OROR, {}});
        p += 2;
      } else {
        toks.push_back({TOK_PIPE, {}});
        p++;
      }
      continue;
    }
    if (*p == '&') {
      if (p[1] == '&') {
        toks.push_back({TOK_ANDAND, {}});
        p += 2;
      } else if (p[1] == '>') {
        if (p[2] == '>') {
          toks.push_back({TOK_AMPGTGT, {}});
          p += 3;
        } else {
          toks.push_back({TOK_AMPGT, {}});
          p += 2;
        }
      } else {
        toks.push_back({TOK_AMP, {}});
        p++;
      }
      continue;
    }
    if (*p == ';') {
      toks.push_back({TOK_SEMI, {}});
      p++;
      continue;
    }
    if (*p == '<') {
      toks.push_back({TOK_LT, {}});
      p++;
      continue;
    }
    if (*p == '>') {
      if (p[1] == '>') {
        toks.push_back({TOK_GTGT, {}});
        p += 2;
      } else if (p[1] == '&') {
        toks.push_back({TOK_DUP, {}});
        p += 2;
      } else {
        toks.push_back({TOK_GT, {}});
        p++;
      }
      continue;
    }
    if (*p == '$' && (p[1] == '@' || p[1] == '*') && word_stop(p[2])) {
      emit_params(toks, true);
      p += 2;
      continue;
    }
    if (*p == '"' && p[1] == '$' && (p[2] == '@' || p[2] == '*') && p[3] == '"') {
      if (p[2] == '@') {
        emit_params(toks, false);
      } else {
        push_word(toks, get_var("*"));
      }
      p += 4;
      continue;
    }
    emit_built(toks, build_word(p));
  }
  toks.push_back({TOK_END, {}});
  return (int)toks.size() - 1;
}

bool parse_assignment(const std::string& word, std::string* name_out,
                      std::string* val_out) {
  if (word.empty() || !is_name_start(word[0])) {
    return false;
  }
  size_t i = 1;
  while (i < word.size() && is_name_char(word[i])) {
    i++;
  }
  if (i >= word.size() || word[i] != '=' || i >= kNameMax) {
    return false;
  }
  *name_out = word.substr(0, i);
  *val_out = word.substr(i + 1);
  return true;
}

bool is_fd_number(const std::string& s, int* fd_out) {
  if (s.empty() || s.size() > 3) {
    return false;
  }
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
    v = v * 10 + (c - '0');
  }
  if (v > 2) {
    /* Only 0/1/2 for now. */
    return false;
  }
  if (fd_out != nullptr) {
    *fd_out = v;
  }
  return true;
}

int store_redir(Cmd* cmd, int rk, int fd, const std::string& path) {
  Redir r;
  r.kind = rk;
  r.path = path;
  if (rk == TOK_LT) {
    if (fd < 0) {
      fd = 0;
    }
    if (fd != 0) {
      out_err("sh: only 0< supported for input\n");
      return -1;
    }
  } else if (rk == TOK_DUP || rk == TOK_AMPGT || rk == TOK_AMPGTGT) {
    if (fd < 0) {
      fd = 1;
    }
  } else {
    if (fd < 0) {
      fd = 1;
    }
    if (fd != 1 && fd != 2) {
      out_err("sh: only 1>/2> supported for output\n");
      return -1;
    }
  }
  r.fd = fd;
  cmd->redirs.push_back(std::move(r));
  return 0;
}

/* Parse one pipeline starting at *io; advances *io past the pipeline. */
int parse_pipeline_at(const std::vector<Tok>& toks, int ntok, int* io,
                      Pipeline* pl) {
  pl->cmds.clear();
  int i = *io;
  while (i < ntok && pl->cmds.size() < kPipeMax) {
    Cmd cmd;
    while (i < ntok && toks[i].kind == TOK_WORD && cmd.assigns.size() < 8) {
      std::string an, av;
      if (cmd.args.empty() && parse_assignment(toks[i].text, &an, &av)) {
        cmd.assigns.emplace_back(std::move(an), std::move(av));
        i++;
        continue;
      }
      break;
    }
    while (i < ntok) {
      if (toks[i].kind == TOK_WORD) {
        /* N> file / N>> file / N< file */
        int nfd = -1;
        if (is_fd_number(toks[i].text, &nfd) && i + 1 < ntok &&
            (toks[i + 1].kind == TOK_LT || toks[i + 1].kind == TOK_GT ||
             toks[i + 1].kind == TOK_GTGT || toks[i + 1].kind == TOK_DUP)) {
          int rk = toks[i + 1].kind;
          i += 2;
          if (i >= ntok || toks[i].kind != TOK_WORD) {
            out_err("sh: redirection missing filename\n");
            return -1;
          }
          if (store_redir(&cmd, rk, nfd, toks[i].text) != 0) {
            return -1;
          }
          i++;
          continue;
        }
        if (cmd.args.size() + 1 >= kArgMax) {
          out_err("sh: too many args\n");
          return -1;
        }
        cmd.args.push_back(toks[i].text);
        i++;
        continue;
      }
      if (toks[i].kind == TOK_LT || toks[i].kind == TOK_GT ||
          toks[i].kind == TOK_GTGT || toks[i].kind == TOK_DUP ||
          toks[i].kind == TOK_AMPGT || toks[i].kind == TOK_AMPGTGT) {
        int rk = toks[i].kind;
        i++;
        if (i >= ntok || toks[i].kind != TOK_WORD) {
          out_err("sh: redirection missing filename\n");
          return -1;
        }
        if (store_redir(&cmd, rk, -1, toks[i].text) != 0) {
          return -1;
        }
        i++;
        continue;
      }
      break;
    }
    if (cmd.args.empty() && cmd.assigns.empty()) {
      out_err("sh: empty command\n");
      return -1;
    }
    pl->cmds.push_back(std::move(cmd));
    if (i < ntok && toks[i].kind == TOK_PIPE) {
      i++;
      if (i >= ntok || toks[i].kind == TOK_ANDAND ||
          toks[i].kind == TOK_OROR || toks[i].kind == TOK_SEMI ||
          toks[i].kind == TOK_END) {
        out_err("sh: pipe with no command\n");
        return -1;
      }
      continue;
    }
    break;
  }
  *io = i;
  return 0;
}

int parse_list(const std::vector<Tok>& toks, int ntok, CmdList* list) {
  list->elems.clear();
  list->background = false;
  int i = 0;
  int join = 0;
  while (i < ntok && toks[i].kind != TOK_END && toks[i].kind != TOK_SEMI &&
         toks[i].kind != TOK_AMP) {
    ListElem elem;
    elem.join_op = join;
    if (parse_pipeline_at(toks, ntok, &i, &elem.pl) != 0) {
      return -1;
    }
    list->elems.push_back(std::move(elem));
    if (i < ntok &&
        (toks[i].kind == TOK_ANDAND || toks[i].kind == TOK_OROR)) {
      join = toks[i].kind;
      i++;
      if (i >= ntok || toks[i].kind == TOK_END || toks[i].kind == TOK_SEMI ||
          toks[i].kind == TOK_AMP) {
        out_err("sh: &&/|| with no command\n");
        return -1;
      }
      continue;
    }
    break;
  }
  if (i < ntok && toks[i].kind == TOK_AMP) {
    list->background = true;
    i++;
  }
  if (i < ntok && toks[i].kind != TOK_END && toks[i].kind != TOK_SEMI) {
    out_err("sh: parse error\n");
    return -1;
  }
  if (list->elems.empty()) {
    out_err("sh: empty command\n");
    return -1;
  }
  return 0;
}

int open_write(const std::string& path, bool append) {
  int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
  int fd = open(path.c_str(), flags, 0644);
  if (fd < 0) {
    errf("sh: cannot open {}\n", path);
  }
  return fd;
}

int apply_one_redir(const Redir& r) {
  if (r.kind == 0) {
    return 0;
  }
  if (r.kind == TOK_DUP) {
    if (r.path == "-") {
      close(r.fd);
      return 0;
    }
    bool digits = !r.path.empty();
    int dst = 0;
    for (char c : r.path) {
      if (c < '0' || c > '9') {
        digits = false;
        break;
      }
      dst = dst * 10 + (c - '0');
    }
    if (!digits) {
      int fd = open_write(r.path, false);
      if (fd < 0) {
        return -1;
      }
      if (dup2(fd, 1) < 0 || dup2(fd, 2) < 0) {
        close(fd);
        return -1;
      }
      close(fd);
      return 0;
    }
    if (dup2(dst, r.fd < 0 ? 1 : r.fd) < 0) {
      return -1;
    }
    return 0;
  }
  if (r.kind == TOK_AMPGT || r.kind == TOK_AMPGTGT) {
    int fd = open_write(r.path, r.kind == TOK_AMPGTGT);
    if (fd < 0) {
      return -1;
    }
    if (dup2(fd, 1) < 0 || dup2(fd, 2) < 0) {
      close(fd);
      return -1;
    }
    close(fd);
    return 0;
  }
  int target = r.fd >= 0 ? r.fd : (r.kind == TOK_LT ? 0 : 1);
  if (r.kind == TOK_LT) {
    int fd = open(r.path.c_str(), O_RDONLY);
    if (fd < 0) {
      errf("sh: cannot open {}\n", r.path);
      return -1;
    }
    if (dup2(fd, target) < 0) {
      close(fd);
      return -1;
    }
    close(fd);
    return 0;
  }
  int fd = open_write(r.path, r.kind == TOK_GTGT);
  if (fd < 0) {
    return -1;
  }
  if (dup2(fd, target) < 0) {
    close(fd);
    return -1;
  }
  close(fd);
  return 0;
}

int apply_redirs(Cmd& cmd) {
  for (const Redir& r : cmd.redirs) {
    if (apply_one_redir(r) != 0) {
      return -1;
    }
  }
  return 0;
}

/* Raw waitpid status to $?: the exit code, or 128+sig when killed by a signal. */
int shell_status(int st) {
  if (WIFSIGNALED(st)) {
    return 128 + WTERMSIG(st);
  }
  if (WIFSTOPPED(st)) {
    return 128 + WSTOPSIG(st);
  }
  return WEXITSTATUS(st);
}

bool cmd_succeeded(int status) { return status == 0; }

bool job_stopped_status(int status) {
  return WIFSTOPPED(status) && WSTOPSIG(status) != 0;
}

std::string pipeline_cmd_str(const Pipeline& pl) {
  std::string s;
  for (size_t ci = 0; ci < pl.cmds.size(); ci++) {
    if (ci > 0) {
      s += " | ";
    }
    const Cmd& c = pl.cmds[ci];
    bool need_sp = false;
    auto add = [&](std::string_view w) {
      if (need_sp) {
        s += ' ';
      }
      s += w;
      need_sp = true;
    };
    for (const auto& a : c.assigns) {
      add(a.first + "=" + a.second);
    }
    for (const auto& a : c.args) {
      add(a);
    }
    for (const Redir& r : c.redirs) {
      if (r.kind == TOK_LT) {
        add("<");
      } else if (r.kind == TOK_GTGT) {
        add(">>");
      } else if (r.kind == TOK_DUP) {
        add(std::format("{}>&", r.fd));
      } else if (r.kind == TOK_AMPGT) {
        add("&>");
      } else if (r.kind == TOK_AMPGTGT) {
        add("&>>");
      } else if (r.fd == 2) {
        add("2>");
      } else {
        add(">");
      }
      add(r.path);
    }
  }
  return s;
}

std::string list_cmd_str(const CmdList& list) {
  std::string s;
  for (size_t i = 0; i < list.elems.size(); i++) {
    if (i > 0) {
      if (list.elems[i].join_op == TOK_ANDAND) {
        s += " && ";
      } else if (list.elems[i].join_op == TOK_OROR) {
        s += " || ";
      } else {
        s += "; ";
      }
    }
    s += pipeline_cmd_str(list.elems[i].pl);
  }
  return s;
}

Job* find_job(int id) {
  for (Job& j : S().jobs) {
    if (j.id == id) {
      return &j;
    }
  }
  return nullptr;
}

Job* find_job_by_pid(pid_t pid) {
  for (Job& j : S().jobs) {
    for (pid_t p : j.pids) {
      if (p == pid) {
        return &j;
      }
    }
  }
  return nullptr;
}

/* Parse %%, %+ , %- , %n , or a bare pid. Returns job id >0, or -pid for raw pid. */
int parse_job_spec(const std::string& spec, std::string* err) {
  if (spec.empty()) {
    if (err) {
      *err = "sh: job expected\n";
    }
    return 0;
  }
  if (spec[0] == '%') {
    std::string_view rest(spec.data() + 1, spec.size() - 1);
    if (rest.empty() || rest == "%" || rest == "+") {
      if (S().current_job == 0) {
        if (err) {
          *err = "sh: no current job\n";
        }
        return 0;
      }
      return S().current_job;
    }
    if (rest == "-") {
      int prev = 0;
      for (const Job& j : S().jobs) {
        if (j.id != S().current_job) {
          prev = j.id;
        }
      }
      if (prev == 0) {
        if (err) {
          *err = "sh: no previous job\n";
        }
        return 0;
      }
      return prev;
    }
    int id = 0;
    for (char c : rest) {
      if (c < '0' || c > '9') {
        if (err) {
          *err = "sh: invalid job spec\n";
        }
        return 0;
      }
      id = id * 10 + (c - '0');
    }
    if (id <= 0 || find_job(id) == nullptr) {
      if (err) {
        *err = "sh: no such job\n";
      }
      return 0;
    }
    return id;
  }
  int pid = 0;
  for (char c : spec) {
    if (c < '0' || c > '9') {
      if (err) {
        *err = "sh: invalid pid\n";
      }
      return 0;
    }
    pid = pid * 10 + (c - '0');
  }
  if (pid <= 0) {
    if (err) {
      *err = "sh: invalid pid\n";
    }
    return 0;
  }
  return -pid; /* negative => raw pid */
}

int register_job(std::vector<pid_t> pids, std::string cmd, pid_t pgid = 0,
                 bool stopped = false) {
  if (pids.empty()) {
    return 0;
  }
  Job j;
  j.id = S().next_job_id++;
  j.pids = std::move(pids);
  j.pgid = pgid != 0 ? pgid : j.pids.front();
  j.cmd = std::move(cmd);
  j.running = true;
  j.stopped = stopped;
  S().current_job = j.id;
  int id = j.id;
  pid_t last = j.pids.back();
  S().jobs.push_back(std::move(j));
  if (S().interactive()) {
    if (stopped) {
      errf("[{}]+ Stopped                 {}\n", id, S().jobs.back().cmd);
    } else {
      errf("[{}] {}\n", id, last);
    }
  }
  return id;
}

void give_terminal(pid_t pgid) {
  if (!S().interactive() || pgid <= 0) {
    return;
  }
  (void)tcsetpgrp(STDIN_FILENO, pgid);
}

void take_terminal() {
  if (!S().interactive()) {
    return;
  }
  (void)tcsetpgrp(STDIN_FILENO, getpgrp());
}

void remove_job(int id) {
  for (auto it = S().jobs.begin(); it != S().jobs.end(); ++it) {
    if (it->id == id) {
      bool was_current = (S().current_job == id);
      S().jobs.erase(it);
      if (was_current) {
        S().current_job = S().jobs.empty() ? 0 : S().jobs.back().id;
      }
      return;
    }
  }
}

void note_job_done(Job& j, bool notify) {
  j.running = false;
  if (notify && S().interactive()) {
    const char* mark = (j.id == S().current_job) ? "+" : "-";
    errf("[{}]{} Done                    {}\n", j.id, mark, j.cmd);
  }
}

/* Reap finished / notice stopped children that belong to tracked jobs. */
void reap_jobs(bool notify) {
  bool progress = true;
  while (progress) {
    progress = false;
    for (Job& j : S().jobs) {
      if (!j.running) {
        continue;
      }
      for (size_t i = 0; i < j.pids.size(); i++) {
        if (j.pids[i] <= 0) {
          continue;
        }
        int st = 0;
        pid_t got = waitpid(j.pids[i], &st, WNOHANG | WUNTRACED | WCONTINUED);
        if (got == 0) {
          continue;
        }
        if (got == j.pids[i]) {
          if (job_stopped_status(st)) {
            j.stopped = true;
            j.status = st;
            progress = true;
            if (notify && S().interactive()) {
              const char* mark = (j.id == S().current_job) ? "+" : "-";
              errf("[{}]{} Stopped                 {}\n", j.id, mark, j.cmd);
            }
          } else if (WIFCONTINUED(st)) {
            j.stopped = false;
            progress = true;
          } else {
            j.pids[i] = -got; /* mark reaped */
            j.status = st;
            j.stopped = false;
            progress = true;
          }
        } else if (got < 0) {
          j.pids[i] = -j.pids[i];
          progress = true;
        }
      }
      bool any_live = false;
      for (pid_t p : j.pids) {
        if (p > 0) {
          any_live = true;
          break;
        }
      }
      if (!any_live) {
        note_job_done(j, notify);
      }
    }
  }
  /* Drop finished jobs after notification (keep stopped jobs). */
  for (auto it = S().jobs.begin(); it != S().jobs.end();) {
    if (!it->running) {
      if (S().current_job == it->id) {
        S().current_job = 0;
      }
      it = S().jobs.erase(it);
    } else {
      ++it;
    }
  }
  if (S().current_job == 0) {
    for (const Job& j : S().jobs) {
      S().current_job = j.id;
    }
  }
}

int wait_job_pids(Job& j) {
  int status = j.status;
  bool saw_int = false;
  give_terminal(j.pgid);
  for (;;) {
    bool any_live = false;
    bool stopped = false;
    for (size_t i = 0; i < j.pids.size(); i++) {
      if (j.pids[i] <= 0) {
        continue;
      }
      any_live = true;
      int st = 0;
      pid_t got = waitpid(j.pids[i], &st, WUNTRACED);
      if (got != j.pids[i]) {
        j.pids[i] = -j.pids[i];
        continue;
      }
      if (WIFSIGNALED(st) && WTERMSIG(st) == SIGINT) {
        saw_int = true;
      }
      report_child_signal(st);
      if (job_stopped_status(st)) {
        j.stopped = true;
        j.status = st;
        stopped = true;
        status = st;
        break;
      }
      j.pids[i] = -j.pids[i];
      j.status = st;
      status = st;
    }
    if (stopped) {
      take_terminal();
      return shell_status(status);
    }
    if (!any_live) {
      break;
    }
  }
  j.status = status;
  j.running = false;
  j.stopped = false;
  take_terminal();
  if (saw_int && S().interactive()) {
    outs("^C\n");
  }
  return shell_status(status);
}

using BuiltinFn = int (*)(Cmd&);

struct Builtin {
  std::string_view name;
  BuiltinFn fn;
};

int bi_exit(Cmd& cmd) {
  int code = S().status();
  if (cmd.args.size() > 1) {
    code = 0;
    for (char c : cmd.args[1]) {
      if (c < '0' || c > '9') {
        break;
      }
      code = code * 10 + (c - '0');
    }
  }
  _exit(code & 0xff);
  return 0;
}

int bi_true(Cmd&) { return 0; }

int bi_false(Cmd&) { return 1; }

std::string cwd_now() {
  char buf[512];
  if (getcwd(buf, sizeof(buf)) == nullptr) {
    return get_var("PWD");
  }
  return buf;
}

int bi_cd(Cmd& cmd) {
  std::string old = get_var("PWD");
  if (old.empty()) {
    old = cwd_now();
  }
  std::string path;
  bool print = false;
  if (cmd.args.size() <= 1) {
    path = get_var("HOME");
  } else if (cmd.args[1] == "-") {
    path = get_var("OLDPWD");
    if (path.empty()) {
      out_err("cd: OLDPWD not set\n");
      return 1;
    }
    print = true;
  } else {
    path = cmd.args[1];
  }
  if (path.empty()) {
    path = "/";
  }
  if (chdir(path.c_str()) != 0) {
    out_err("cd: failed\n");
    return 1;
  }
  std::string now = cwd_now();
  (void)set_var("OLDPWD", old, true);
  (void)set_var("PWD", now, true);
  if (print) {
    std::println("{}", now);
  }
  return 0;
}

int bi_pwd(Cmd&) {
  char cwd[256];
  if (getcwd(cwd, sizeof(cwd)) == nullptr) {
    out_err("pwd: failed\n");
    return 1;
  }
  std::println("{}", cwd);
  return 0;
}

std::string interp_esc(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '\\' || i + 1 >= s.size()) {
      o.push_back(s[i]);
      continue;
    }
    char e = s[++i];
    if (e == 'n') {
      o.push_back('\n');
    } else if (e == 't') {
      o.push_back('\t');
    } else if (e == 'r') {
      o.push_back('\r');
    } else if (e == 'e') {
      o.push_back('\033');
    } else if (e == '\\') {
      o.push_back('\\');
    } else {
      o.push_back(e);
    }
  }
  return o;
}

int bi_echo(Cmd& cmd) {
  bool newline = true;
  bool esc = false;
  size_t i = 1;
  while (i < cmd.args.size() && cmd.args[i].size() > 1 && cmd.args[i][0] == '-') {
    bool flags = true;
    bool n = newline;
    bool e = esc;
    for (size_t k = 1; k < cmd.args[i].size(); k++) {
      if (cmd.args[i][k] == 'n') {
        n = false;
      } else if (cmd.args[i][k] == 'e') {
        e = true;
      } else if (cmd.args[i][k] == 'E') {
        e = false;
      } else {
        flags = false;
        break;
      }
    }
    if (!flags) {
      break;
    }
    newline = n;
    esc = e;
    i++;
  }
  std::string line;
  for (; i < cmd.args.size(); i++) {
    if (!line.empty()) {
      line.push_back(' ');
    }
    line += esc ? interp_esc(cmd.args[i]) : cmd.args[i];
  }
  if (newline) {
    line.push_back('\n');
  }
  if (!line.empty()) {
    write_all(1, line.data(), line.size());
  }
  return 0;
}

int bi_export(Cmd& cmd) {
  if (cmd.args.size() == 1) {
    for (const auto& kv : S().vars) {
      if (kv.second.exported) {
        std::println("export {}={}", kv.first, kv.second.value);
      }
    }
    return 0;
  }
  for (size_t i = 1; i < cmd.args.size(); i++) {
    std::string an, av;
    if (parse_assignment(cmd.args[i], &an, &av)) {
      (void)set_var(an, av, true);
    } else {
      auto it = S().vars.find(cmd.args[i]);
      if (it != S().vars.end()) {
        it->second.exported = true;
        rebuild_environ();
      } else {
        (void)set_var(cmd.args[i], "", true);
      }
    }
  }
  return 0;
}

int bi_unset(Cmd& cmd) {
  for (size_t i = 1; i < cmd.args.size(); i++) {
    unset_var(cmd.args[i]);
  }
  return 0;
}

int bi_help(Cmd&);
int bi_jobs(Cmd&);
int bi_fg(Cmd&);
int bi_bg(Cmd&);
int bi_wait(Cmd&);
int bi_test(Cmd&);
int bi_alias(Cmd&);
int bi_unalias(Cmd&);
int bi_type(Cmd&);
int bi_command(Cmd&);
int bi_source(Cmd&);
int bi_set(Cmd&);
int bi_eval(Cmd&);
int bi_read(Cmd&);
int bi_printf(Cmd&);
int bi_shift(Cmd&);
int bi_break(Cmd&);
int bi_continue(Cmd&);
int bi_return(Cmd&);
int bi_local(Cmd&);
int bi_history(Cmd&);
int bi_pushd(Cmd&);
int bi_popd(Cmd&);
int bi_dirs(Cmd&);
int bi_exec(Cmd&);
int bi_let(Cmd&);
int bi_complete(Cmd&);

constexpr Builtin k_builtins[] = {
    {"cd", bi_cd},         {"pwd", bi_pwd},       {"echo", bi_echo},
    {"export", bi_export}, {"unset", bi_unset},   {"exit", bi_exit},
    {"help", bi_help},     {"true", bi_true},     {":", bi_true},
    {"false", bi_false},   {"jobs", bi_jobs},
    {"fg", bi_fg},         {"bg", bi_bg},         {"wait", bi_wait},
    {"test", bi_test},     {"[", bi_test},        {"alias", bi_alias},
    {"unalias", bi_unalias}, {"type", bi_type},   {"command", bi_command},
    {"source", bi_source}, {".", bi_source},      {"set", bi_set},
    {"eval", bi_eval},     {"read", bi_read},     {"printf", bi_printf},
    {"shift", bi_shift},   {"break", bi_break},   {"continue", bi_continue},
    {"return", bi_return}, {"local", bi_local},   {"history", bi_history},
    {"pushd", bi_pushd},   {"popd", bi_popd},     {"dirs", bi_dirs},
    {"exec", bi_exec},     {"let", bi_let},       {"complete", bi_complete},
};

const Builtin* find_builtin(std::string_view name) {
  for (const Builtin& b : k_builtins) {
    if (b.name == name) {
      return &b;
    }
  }
  return nullptr;
}

bool is_builtin(const std::string& name) {
  return find_builtin(name) != nullptr;
}

int run_builtin(Cmd& cmd) {
  const Builtin* b = find_builtin(cmd.args[0]);
  if (b == nullptr) {
    return 127;
  }
  return b->fn(cmd);
}

int bi_help(Cmd&) {
  std::print("sh:");
  for (const Builtin& b : k_builtins) {
    if (b.name == ":") {
      continue;
    }
    std::print(" {}", b.name);
  }
  std::println("");
  outs("    pipelines |  lists && ||  background &  if/while/for\n");
  outs("    redirs < > >> N> N>> N>&M &>  Tab completes\n");
  outs("    history  !! !$ !n !-n !str !?pat?\n");
  outs("    $NAME ${NAME} $(cmd) $((arith)) globs  PS1 colors\n");
  return 0;
}

int bi_jobs(Cmd&) {
  reap_jobs(false);
  for (const Job& j : S().jobs) {
    const char* mark = (j.id == S().current_job) ? "+" : "-";
    const char* state = j.stopped ? "Stopped" : "Running";
    errf("[{}]{} {:<23} {}\n", j.id, mark, state, j.cmd);
  }
  return 0;
}

int bi_fg(Cmd& cmd) {
  reap_jobs(false);
  std::string err;
  int spec = 0;
  if (cmd.args.size() >= 2) {
    spec = parse_job_spec(cmd.args[1], &err);
  } else if (S().current_job != 0) {
    spec = S().current_job;
  } else {
    out_err("fg: no current job\n");
    return 1;
  }
  if (spec == 0) {
    out_err(err);
    return 1;
  }
  if (spec < 0) {
    out_err("fg: job id required (use %n)\n");
    return 1;
  }
  Job* j = find_job(spec);
  if (j == nullptr) {
    out_err("fg: no such job\n");
    return 1;
  }
  S().current_job = j->id;
  if (S().interactive()) {
    errf("{}\n", j->cmd);
  }
  /* Hand the tty over before SIGCONT so a resumed writer is foreground. */
  if (j->pgid > 0) {
    give_terminal(j->pgid);
    (void)kill(-j->pgid, SIGCONT);
  } else {
    for (pid_t p : j->pids) {
      if (p > 0) {
        (void)kill(p, SIGCONT);
      }
    }
  }
  j->stopped = false;
  int status = wait_job_pids(*j);
  if (j->stopped) {
    if (S().interactive()) {
      errf("\n[{}]+ Stopped                 {}\n", j->id, j->cmd);
    }
    return 0;
  }
  remove_job(j->id);
  return status;
}

int bi_bg(Cmd& cmd) {
  reap_jobs(false);
  std::string err;
  int spec = 0;
  if (cmd.args.size() >= 2) {
    spec = parse_job_spec(cmd.args[1], &err);
  } else if (S().current_job != 0) {
    spec = S().current_job;
  } else {
    out_err("bg: no current job\n");
    return 1;
  }
  if (spec == 0) {
    out_err(err);
    return 1;
  }
  if (spec < 0) {
    out_err("bg: job id required (use %n)\n");
    return 1;
  }
  Job* j = find_job(spec);
  if (j == nullptr) {
    out_err("bg: no such job\n");
    return 1;
  }
  S().current_job = j->id;
  if (j->pgid > 0) {
    (void)kill(-j->pgid, SIGCONT);
  } else {
    for (pid_t p : j->pids) {
      if (p > 0) {
        (void)kill(p, SIGCONT);
      }
    }
  }
  j->stopped = false;
  if (S().interactive()) {
    errf("[{}]+ {} &\n", j->id, j->cmd);
  }
  return 0;
}

int bi_wait(Cmd& cmd) {
  reap_jobs(false);
  if (cmd.args.size() < 2) {
    int status = 0;
    while (!S().jobs.empty()) {
      Job& j = S().jobs.front();
      status = wait_job_pids(j);
      remove_job(j.id);
    }
    return status;
  }
  std::string err;
  int spec = parse_job_spec(cmd.args[1], &err);
  if (spec == 0) {
    out_err(err);
    return 1;
  }
  if (spec > 0) {
    Job* j = find_job(spec);
    if (j == nullptr) {
      out_err("wait: no such job\n");
      return 1;
    }
    int status = wait_job_pids(*j);
    remove_job(j->id);
    return status;
  }
  pid_t pid = static_cast<pid_t>(-spec);
  int st = 0;
  if (waitpid(pid, &st, 0) != pid) {
    out_err("wait: pid not a child\n");
    return 1;
  }
  if (Job* j = find_job_by_pid(pid); j != nullptr) {
    for (pid_t& p : j->pids) {
      if (p == pid) {
        p = -pid;
      }
    }
    bool any = false;
    for (pid_t p : j->pids) {
      if (p > 0) {
        any = true;
        break;
      }
    }
    if (!any) {
      j->status = st;
      remove_job(j->id);
    }
  }
  return shell_status(st);
}

std::string find_on_path(const std::string& name) {
  if (name.empty()) {
    return {};
  }
  if (name.find('/') != std::string::npos) {
    return access(name.c_str(), X_OK) == 0 ? name : std::string{};
  }
  std::string path = get_var("PATH");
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
    std::string full = dir + "/" + name;
    if (access(full.c_str(), X_OK) == 0) {
      return full;
    }
    if (j == path.size()) {
      break;
    }
    i = j + 1;
  }
  return {};
}

int describe_name(const std::string& name, bool path_only) {
  std::string al;
  if (!path_only && sh_lookup_alias(name, &al)) {
    std::println("alias {}='{}'", name, al);
    return 0;
  }
  if (!path_only && sh_is_function(name)) {
    std::println("{} is a function", name);
    return 0;
  }
  if (!path_only && is_builtin(name)) {
    std::println("{} is a shell builtin", name);
    return 0;
  }
  std::string p = find_on_path(name);
  if (!p.empty()) {
    if (path_only) {
      std::println("{}", p);
    } else {
      std::println("{} is {}", name, p);
    }
    return 0;
  }
  if (!path_only) {
    errf("type: {}: not found\n", name);
  }
  return 1;
}

bool file_kind(const std::string& path, int op) {
  if (op == 0) {
    return access(path.c_str(), F_OK) == 0;
  }
  if (op == 1) {
    return access(path.c_str(), R_OK) == 0;
  }
  if (op == 2) {
    return access(path.c_str(), W_OK) == 0;
  }
  if (op == 3) {
    return access(path.c_str(), X_OK) == 0;
  }
  struct stat st{};
  if ((op == 7 ? lstat(path.c_str(), &st) : stat(path.c_str(), &st)) != 0) {
    return false;
  }
  if (op == 4) {
    return S_ISREG(st.st_mode);
  }
  if (op == 5) {
    return S_ISDIR(st.st_mode);
  }
  if (op == 6) {
    return st.st_size > 0;
  }
  if (op == 7) {
    return S_ISLNK(st.st_mode);
  }
  return false;
}

int unary_test(const std::string& op, const std::string& val, bool* err) {
  if (op == "-n") {
    return val.empty() ? 1 : 0;
  }
  if (op == "-z") {
    return val.empty() ? 0 : 1;
  }
  int kind = -1;
  if (op == "-e") {
    kind = 0;
  } else if (op == "-r") {
    kind = 1;
  } else if (op == "-w") {
    kind = 2;
  } else if (op == "-x") {
    kind = 3;
  } else if (op == "-f") {
    kind = 4;
  } else if (op == "-d") {
    kind = 5;
  } else if (op == "-s") {
    kind = 6;
  } else if (op == "-L" || op == "-h") {
    kind = 7;
  }
  if (kind < 0) {
    *err = true;
    return 2;
  }
  return file_kind(val, kind) ? 0 : 1;
}

bool is_binop(const std::string& s) {
  return s == "=" || s == "==" || s == "!=" || s == "-eq" || s == "-ne" ||
         s == "-lt" || s == "-le" || s == "-gt" || s == "-ge";
}

bool is_unary_op(const std::string& s) {
  return s == "-n" || s == "-z" || s == "-e" || s == "-f" || s == "-d" ||
         s == "-r" || s == "-w" || s == "-x" || s == "-s" || s == "-L" ||
         s == "-h";
}

struct TestEv {
  const std::vector<std::string>& a;
  size_t i = 0;
  size_t end = 0;
  bool err = false;
  int eval_or();
  int eval_and();
  int eval_not();
  int eval_prim();
};

int TestEv::eval_or() {
  int left = eval_and();
  while (!err && i < end && a[i] == "-o") {
    i++;
    int right = eval_and();
    left = (left == 0 || right == 0) ? 0 : 1;
  }
  return left;
}

int TestEv::eval_and() {
  int left = eval_not();
  while (!err && i < end && a[i] == "-a") {
    i++;
    int right = eval_not();
    left = (left == 0 && right == 0) ? 0 : 1;
  }
  return left;
}

int TestEv::eval_not() {
  if (i < end && a[i] == "!") {
    i++;
    int r = eval_not();
    return r == 0 ? 1 : 0;
  }
  return eval_prim();
}

int TestEv::eval_prim() {
  if (i >= end) {
    err = true;
    return 1;
  }
  if (a[i] == "(") {
    i++;
    int r = eval_or();
    if (i >= end || a[i] != ")") {
      err = true;
      return 1;
    }
    i++;
    return r;
  }
  if (is_unary_op(a[i]) && i + 1 < end && !is_binop(a[i + 1]) &&
      a[i + 1] != "-a" && a[i + 1] != "-o" && a[i + 1] != ")") {
    std::string op = a[i];
    std::string val = a[i + 1];
    i += 2;
    return unary_test(op, val, &err);
  }
  if (i + 1 >= end || a[i + 1] == ")" || a[i + 1] == "-a" || a[i + 1] == "-o") {
    int r = a[i].empty() ? 1 : 0;
    i++;
    return r;
  }
  if (i + 2 < end && is_binop(a[i + 1])) {
    std::string l = a[i];
    std::string op = a[i + 1];
    std::string r = a[i + 2];
    i += 3;
    if (op == "=" || op == "==") {
      return l == r ? 0 : 1;
    }
    if (op == "!=") {
      return l != r ? 0 : 1;
    }
    long ln = to_long(l);
    long rn = to_long(r);
    if (op == "-eq") {
      return ln == rn ? 0 : 1;
    }
    if (op == "-ne") {
      return ln != rn ? 0 : 1;
    }
    if (op == "-lt") {
      return ln < rn ? 0 : 1;
    }
    if (op == "-le") {
      return ln <= rn ? 0 : 1;
    }
    if (op == "-gt") {
      return ln > rn ? 0 : 1;
    }
    if (op == "-ge") {
      return ln >= rn ? 0 : 1;
    }
  }
  err = true;
  return 1;
}

int bi_test(Cmd& cmd) {
  size_t b = 1;
  size_t e = cmd.args.size();
  if (cmd.args[0] == "[") {
    if (e < 2 || cmd.args.back() != "]") {
      out_err("[: missing ]\n");
      return 2;
    }
    e--;
  }
  if (b >= e) {
    return 1;
  }
  TestEv ev{cmd.args, b, e, false};
  int r = ev.eval_or();
  if (ev.err || ev.i != ev.end) {
    out_err("test: bad expression\n");
    return 2;
  }
  return r;
}

int bi_alias(Cmd& cmd) {
  if (cmd.args.size() == 1) {
    for (const auto& kv : S().aliases) {
      std::println("alias {}='{}'", kv.first, kv.second);
    }
    return 0;
  }
  int rc = 0;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    size_t eq = cmd.args[i].find('=');
    if (eq == std::string::npos) {
      auto it = S().aliases.find(cmd.args[i]);
      if (it == S().aliases.end()) {
        errf("alias: {} not found\n", cmd.args[i]);
        rc = 1;
      } else {
        std::println("alias {}='{}'", it->first, it->second);
      }
    } else {
      std::string n = cmd.args[i].substr(0, eq);
      if (n.empty() || !is_name_start(n[0])) {
        errf("alias: bad name\n");
        rc = 1;
        continue;
      }
      S().aliases[n] = cmd.args[i].substr(eq + 1);
    }
  }
  return rc;
}

int bi_unalias(Cmd& cmd) {
  if (cmd.args.size() == 2 && cmd.args[1] == "-a") {
    S().aliases.clear();
    return 0;
  }
  int rc = 0;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    if (S().aliases.erase(cmd.args[i]) == 0) {
      errf("unalias: {} not found\n", cmd.args[i]);
      rc = 1;
    }
  }
  return rc;
}

std::string complete_quote(const std::string& text) {
  std::string out = "'";
  for (char c : text) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

void print_compspec(const std::string& name, const CompSpec& spec) {
  if (spec.kind == CompSpec::Kind::Function) {
    std::println("complete -F {} {}", spec.value, name);
  } else if (spec.kind == CompSpec::Kind::Words) {
    std::println("complete -W {} {}", complete_quote(spec.value), name);
  } else {
    std::println("complete -C {} {}", complete_quote(spec.value), name);
  }
}

int bi_complete(Cmd& cmd) {
  bool print = false;
  bool remove = false;
  bool have_spec = false;
  CompSpec spec;
  std::vector<std::string> names;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    const std::string& a = cmd.args[i];
    if (a == "-p") {
      print = true;
      continue;
    }
    if (a == "-r") {
      remove = true;
      continue;
    }
    if (a == "-C" || a == "-F" || a == "-W") {
      if (i + 1 >= cmd.args.size()) {
        errf("complete: {} requires an argument\n", a);
        return 2;
      }
      have_spec = true;
      spec.value = cmd.args[++i];
      if (a == "-F") {
        spec.kind = CompSpec::Kind::Function;
      } else if (a == "-W") {
        spec.kind = CompSpec::Kind::Words;
      } else {
        spec.kind = CompSpec::Kind::Command;
      }
      continue;
    }
    if (a == "--") {
      for (size_t j = i + 1; j < cmd.args.size(); j++) {
        names.push_back(cmd.args[j]);
      }
      break;
    }
    if (!a.empty() && a[0] == '-' && a != "-") {
      errf("complete: invalid option -- {}\n", a);
      return 2;
    }
    names.push_back(a);
  }

  if (remove) {
    if (names.empty()) {
      S().compspecs.clear();
      return 0;
    }
    int rc = 0;
    for (const std::string& n : names) {
      if (S().compspecs.erase(n) == 0) {
        errf("complete: {}: no completion specification\n", n);
        rc = 1;
      }
    }
    return rc;
  }

  if (!have_spec || print) {
    if (names.empty()) {
      std::vector<std::string> keys;
      keys.reserve(S().compspecs.size());
      for (const auto& kv : S().compspecs) {
        keys.push_back(kv.first);
      }
      std::sort(keys.begin(), keys.end());
      for (const std::string& k : keys) {
        print_compspec(k, S().compspecs[k]);
      }
      return 0;
    }
    int rc = 0;
    for (const std::string& n : names) {
      auto it = S().compspecs.find(n);
      if (it == S().compspecs.end()) {
        errf("complete: {}: no completion specification\n", n);
        rc = 1;
      } else {
        print_compspec(n, it->second);
      }
    }
    return rc;
  }

  if (names.empty()) {
    errf("complete: usage: complete [-p] [-r] [-C cmd] [-F func] [-W words] [name ...]\n");
    return 2;
  }
  for (const std::string& n : names) {
    S().compspecs[n] = spec;
  }
  return 0;
}

int bi_type(Cmd& cmd) {
  if (cmd.args.size() < 2) {
    return 0;
  }
  int rc = 0;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    if (describe_name(cmd.args[i], false) != 0) {
      rc = 1;
    }
  }
  return rc;
}

int bi_command(Cmd& cmd) {
  bool show = false;
  size_t i = 1;
  if (i < cmd.args.size() && (cmd.args[i] == "-v" || cmd.args[i] == "-V")) {
    show = true;
    i++;
  }
  if (i >= cmd.args.size()) {
    return show ? 1 : 0;
  }
  if (show) {
    return describe_name(cmd.args[i], true);
  }
  S().set_plain(true);
  Cmd inner;
  inner.args.assign(cmd.args.begin() + static_cast<std::ptrdiff_t>(i),
                    cmd.args.end());
  int rc = 127;
  if (is_builtin(inner.args[0])) {
    rc = run_builtin(inner);
  } else {
    pid_t pid = fork();
    if (pid < 0) {
      rc = 1;
    } else if (pid == 0) {
      run_external_child(inner);
    } else {
      int st = 0;
      rc = waitpid(pid, &st, 0) == pid ? shell_status(st) : 1;
    }
  }
  S().set_plain(false);
  return rc;
}

int read_whole(const char* path, std::string* out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return -1;
  }
  char buf[512];
  while (out->size() < (1u << 20)) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      close(fd);
      return -1;
    }
    if (n == 0) {
      break;
    }
    out->append(buf, static_cast<size_t>(n));
  }
  close(fd);
  return 0;
}

int bi_source(Cmd& cmd) {
  if (cmd.args.size() < 2) {
    out_err("source: filename required\n");
    return 1;
  }
  std::string text;
  if (read_whole(cmd.args[1].c_str(), &text) != 0) {
    errf("source: {}: cannot open\n", cmd.args[1]);
    return 1;
  }
  bool has = cmd.args.size() > 2;
  if (has) {
    sh_save_pos();
    sh_set_pos(std::vector<std::string>(cmd.args.begin() + 2, cmd.args.end()));
  }
  S().enter_source();
  int st = sh_exec_text(text);
  S().leave_source();
  if (static_cast<int>(S().flow()) == SH_FLOW_RETURN) {
    st = S().flow_status();
    S().clear_flow();
  }
  if (has) {
    sh_restore_pos();
  }
  return st;
}

int bi_set(Cmd& cmd) {
  if (cmd.args.size() == 1) {
    for (const auto& kv : S().vars) {
      std::println("{}={}", kv.first, kv.second.value);
    }
    return 0;
  }
  for (size_t i = 1; i < cmd.args.size(); i++) {
    const std::string& a = cmd.args[i];
    if (a == "--") {
      S().pos.assign(cmd.args.begin() + static_cast<std::ptrdiff_t>(i + 1),
                   cmd.args.end());
      return 0;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
      for (size_t k = 1; k < a.size(); k++) {
        if (a[k] == 'e') {
          S().set_errexit(true);
        } else if (a[k] == 'x') {
          S().set_xtrace(true);
        } else if (a[k] == 'f') {
          S().set_noglob(true);
        } else {
          errf("set: unknown option -{}\n", a[k]);
          return 1;
        }
      }
      continue;
    }
    if (a.size() >= 2 && a[0] == '+') {
      for (size_t k = 1; k < a.size(); k++) {
        if (a[k] == 'e') {
          S().set_errexit(false);
        } else if (a[k] == 'x') {
          S().set_xtrace(false);
        } else if (a[k] == 'f') {
          S().set_noglob(false);
        } else {
          errf("set: unknown option +{}\n", a[k]);
          return 1;
        }
      }
      continue;
    }
    S().pos.assign(cmd.args.begin() + static_cast<std::ptrdiff_t>(i), cmd.args.end());
    return 0;
  }
  return 0;
}

int bi_eval(Cmd& cmd) {
  std::string s;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    if (i > 1) {
      s.push_back(' ');
    }
    s += cmd.args[i];
  }
  return sh_exec_text(s);
}

int bi_read(Cmd& cmd) {
  std::string line;
  for (;;) {
    char c = 0;
    ssize_t n = read(0, &c, 1);
    if (n <= 0 || c == '\n') {
      break;
    }
    if (c != '\r') {
      line.push_back(c);
    }
  }
  if (cmd.args.size() <= 1) {
    return 0;
  }
  std::string ifs = ifs_value();
  size_t pos = 0;
  size_t nvars = cmd.args.size() - 1;
  for (size_t v = 0; v < nvars; v++) {
    if (v + 1 == nvars) {
      while (pos < line.size() && ifs.find(line[pos]) != std::string::npos) {
        pos++;
      }
      (void)set_var(cmd.args[v + 1], line.substr(pos), false);
      break;
    }
    while (pos < line.size() && ifs.find(line[pos]) != std::string::npos) {
      pos++;
    }
    size_t j = pos;
    while (j < line.size() && ifs.find(line[j]) == std::string::npos) {
      j++;
    }
    (void)set_var(cmd.args[v + 1], line.substr(pos, j - pos), false);
    pos = j;
  }
  return 0;
}

int bi_printf(Cmd& cmd) {
  if (cmd.args.size() < 2) {
    out_err("printf: usage: printf FORMAT [ARG]...\n");
    return 1;
  }
  const std::string& fmt = cmd.args[1];
  size_t ai = 2;
  std::string out;
  for (size_t i = 0; i < fmt.size(); i++) {
    if (fmt[i] == '\\' && i + 1 < fmt.size()) {
      char e = fmt[++i];
      if (e == 'n') {
        out.push_back('\n');
      } else if (e == 't') {
        out.push_back('\t');
      } else if (e == 'r') {
        out.push_back('\r');
      } else if (e == 'e') {
        out.push_back('\033');
      } else if (e == '\\') {
        out.push_back('\\');
      } else {
        out.push_back(e);
      }
      continue;
    }
    if (fmt[i] != '%' || i + 1 >= fmt.size()) {
      out.push_back(fmt[i]);
      continue;
    }
    char spec = fmt[++i];
    if (spec == '%') {
      out.push_back('%');
      continue;
    }
    std::string arg = ai < cmd.args.size() ? cmd.args[ai++] : "";
    if (spec == 's') {
      out += arg;
    } else if (spec == 'c') {
      out.push_back(arg.empty() ? '\0' : arg[0]);
    } else if (spec == 'd' || spec == 'i') {
      out += std::format("{}", to_long(arg));
    } else if (spec == 'u' || spec == 'x' || spec == 'o') {
      unsigned long v = static_cast<unsigned long>(to_long(arg));
      if (spec == 'x') {
        out += std::format("{:x}", v);
      } else if (spec == 'o') {
        out += std::format("{:o}", v);
      } else {
        out += std::format("{}", v);
      }
    } else {
      out.push_back('%');
      out.push_back(spec);
    }
  }
  if (!out.empty()) {
    write_all(1, out.data(), out.size());
  }
  return 0;
}

int small_int(const std::string& s, int* out) {
  if (s.empty()) {
    return -1;
  }
  int n = 0;
  for (char c : s) {
    if (c < '0' || c > '9') {
      return -1;
    }
    n = n * 10 + (c - '0');
  }
  *out = n;
  return 0;
}

int bi_shift(Cmd& cmd) {
  int n = 1;
  if (cmd.args.size() > 1 && small_int(cmd.args[1], &n) != 0) {
    out_err("shift: numeric argument required\n");
    return 1;
  }
  if (n < 0 || static_cast<size_t>(n) > S().pos.size()) {
    out_err("shift: too far\n");
    return 1;
  }
  S().pos.erase(S().pos.begin(), S().pos.begin() + n);
  return 0;
}

int bi_break(Cmd& cmd) {
  int n = 1;
  if (cmd.args.size() > 1 && (small_int(cmd.args[1], &n) != 0 || n <= 0)) {
    out_err("break: numeric argument required\n");
    return 1;
  }
  S().set_break_n(n);
  S().set_flow(Flow::Break, 0);
  return 0;
}

int bi_continue(Cmd& cmd) {
  int n = 1;
  if (cmd.args.size() > 1 && (small_int(cmd.args[1], &n) != 0 || n <= 0)) {
    out_err("continue: numeric argument required\n");
    return 1;
  }
  S().set_break_n(n);
  S().set_flow(Flow::Continue, 0);
  return 0;
}

int bi_return(Cmd& cmd) {
  if (S().func_depth() == 0 && S().source_depth() == 0) {
    out_err("return: not in a function or sourced script\n");
    return 1;
  }
  int code = S().status();
  if (cmd.args.size() > 1 && small_int(cmd.args[1], &code) != 0) {
    out_err("return: numeric argument required\n");
    return 1;
  }
  S().set_flow(Flow::Return, code & 0xff);
  return code & 0xff;
}

void remember_local(const std::string& name) {
  if (S().scopes.empty()) {
    return;
  }
  for (const SavedVar& s : S().scopes.back()) {
    if (s.name == name) {
      return;
    }
  }
  SavedVar sv;
  sv.name = name;
  auto it = S().vars.find(name);
  sv.existed = it != S().vars.end();
  if (sv.existed) {
    sv.var = it->second;
  }
  S().scopes.back().push_back(std::move(sv));
}

int bi_local(Cmd& cmd) {
  if (S().func_depth() <= 0 || S().scopes.empty()) {
    out_err("local: only in a function\n");
    return 1;
  }
  for (size_t i = 1; i < cmd.args.size(); i++) {
    std::string name;
    std::string val;
    if (parse_assignment(cmd.args[i], &name, &val)) {
      remember_local(name);
      (void)set_var(name, val, false);
    } else {
      remember_local(cmd.args[i]);
      (void)set_var(cmd.args[i], "", false);
    }
  }
  return 0;
}

int bi_history(Cmd& cmd) {
  if (cmd.args.size() > 1 && cmd.args[1] == "-c") {
    sh_history_clear();
    return 0;
  }
  sh_history_show();
  return 0;
}

void show_dirs() {
  std::string line = cwd_now();
  for (auto it = S().dirstack.rbegin(); it != S().dirstack.rend(); ++it) {
    line.push_back(' ');
    line += *it;
  }
  std::println("{}", line);
}

int bi_pushd(Cmd& cmd) {
  std::string cur = cwd_now();
  if (cmd.args.size() <= 1) {
    if (S().dirstack.empty()) {
      out_err("pushd: no other directory\n");
      return 1;
    }
    std::string top = S().dirstack.back();
    S().dirstack.pop_back();
    if (chdir(top.c_str()) != 0) {
      S().dirstack.push_back(top);
      out_err("pushd: failed\n");
      return 1;
    }
    S().dirstack.push_back(cur);
  } else {
    if (chdir(cmd.args[1].c_str()) != 0) {
      out_err("pushd: failed\n");
      return 1;
    }
    S().dirstack.push_back(cur);
  }
  (void)set_var("OLDPWD", cur, true);
  (void)set_var("PWD", cwd_now(), true);
  show_dirs();
  return 0;
}

int bi_popd(Cmd&) {
  if (S().dirstack.empty()) {
    out_err("popd: directory stack empty\n");
    return 1;
  }
  std::string dest = S().dirstack.back();
  S().dirstack.pop_back();
  std::string cur = cwd_now();
  if (chdir(dest.c_str()) != 0) {
    S().dirstack.push_back(dest);
    out_err("popd: failed\n");
    return 1;
  }
  (void)set_var("OLDPWD", cur, true);
  (void)set_var("PWD", cwd_now(), true);
  show_dirs();
  return 0;
}

int bi_dirs(Cmd&) {
  show_dirs();
  return 0;
}

int bi_exec(Cmd& cmd) {
  S().set_keep_redirs(true);
  if (cmd.args.size() <= 1) {
    return 0;
  }
  std::vector<char*> argv;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    argv.push_back(cmd.args[i].data());
  }
  argv.push_back(nullptr);
  execvp(argv[0], argv.data());
  errf("exec: {}: not found\n", argv[0]);
  return 127;
}

int bi_let(Cmd& cmd) {
  if (cmd.args.size() < 2) {
    return 1;
  }
  long v = 0;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    bool ok = true;
    v = arith_eval(cmd.args[i].c_str(), &ok);
    if (!ok) {
      out_err("let: bad expression\n");
      return 1;
    }
  }
  return v != 0 ? 0 : 1;
}

void apply_assigns(Cmd& cmd, bool export_all) {
  for (auto& a : cmd.assigns) {
    (void)set_var(a.first, a.second, export_all);
  }
}

[[noreturn]] void run_external_child(Cmd& cmd) {
  apply_assigns(cmd, true);
  if (apply_redirs(cmd) != 0) {
    _exit(1);
  }
  std::vector<char*> argv;
  argv.reserve(cmd.args.size() + 1);
  for (std::string& s : cmd.args) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);
  execvp(argv[0], argv.data());
  if (errno == ENOENT) {
    errf("sh: {}: not found\n", argv[0]);
  } else {
    errf("sh: {}: {}\n", argv[0], strerror(errno));
  }
  _exit(127);
}

void expand_aliases(Cmd& cmd) {
  if (S().plain() || cmd.args.empty()) {
    return;
  }
  std::vector<std::string> seen;
  size_t idx = 0;
  for (int n = 0; n < 16; n++) {
    if (idx >= cmd.args.size()) {
      return;
    }
    auto it = S().aliases.find(cmd.args[idx]);
    if (it == S().aliases.end()) {
      return;
    }
    for (const std::string& s : seen) {
      if (s == cmd.args[idx]) {
        return;
      }
    }
    seen.push_back(cmd.args[idx]);
    std::string val = it->second;
    bool cont = !val.empty() && (val.back() == ' ' || val.back() == '\t');
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) {
      val.pop_back();
    }
    std::vector<Tok> toks;
    tokenize(val.c_str(), toks);
    std::vector<std::string> repl;
    for (const Tok& t : toks) {
      if (t.kind == TOK_WORD) {
        repl.push_back(t.text);
      }
    }
    cmd.args.erase(cmd.args.begin() + static_cast<std::ptrdiff_t>(idx));
    cmd.args.insert(cmd.args.begin() + static_cast<std::ptrdiff_t>(idx),
                    repl.begin(), repl.end());
    if (!cont) {
      return;
    }
    idx += repl.size();
  }
}

int call_builtin_fn(Cmd& cmd) { return run_builtin(cmd); }

int call_function_fn(Cmd& cmd) { return sh_call_function(cmd.args); }

int invoke_shell(Cmd& cmd, int (*fn)(Cmd&)) {
  int saved0 = -1, saved1 = -1, saved2 = -1;
  apply_assigns(cmd, false);
  if (!cmd.redirs.empty()) {
    saved0 = dup(0);
    saved1 = dup(1);
    saved2 = dup(2);
    if (apply_redirs(cmd) != 0) {
      if (saved0 >= 0) {
        close(saved0);
      }
      if (saved1 >= 0) {
        close(saved1);
      }
      if (saved2 >= 0) {
        close(saved2);
      }
      return 1;
    }
  }
  int rc = fn(cmd);
  if (!S().keep_redirs()) {
    if (saved0 >= 0) {
      (void)dup2(saved0, 0);
      close(saved0);
    }
    if (saved1 >= 0) {
      (void)dup2(saved1, 1);
      close(saved1);
    }
    if (saved2 >= 0) {
      (void)dup2(saved2, 2);
      close(saved2);
    }
  } else {
    if (saved0 >= 0) {
      close(saved0);
    }
    if (saved1 >= 0) {
      close(saved1);
    }
    if (saved2 >= 0) {
      close(saved2);
    }
  }
  S().set_keep_redirs(false);
  return rc;
}

int run_pipeline_foreground_builtin(Cmd& cmd) {
  return invoke_shell(cmd, call_builtin_fn);
}

int run_pipeline(Pipeline& pl, bool background) {
  if (!S().plain()) {
    for (Cmd& c : pl.cmds) {
      expand_aliases(c);
    }
  }
  if (S().xtrace() && !(pl.cmds.size() == 1 && pl.cmds[0].args.empty() &&
                    pl.cmds[0].assigns.empty())) {
    errf("+ {}\n", pipeline_cmd_str(pl));
  }
  if (pl.cmds.size() == 1 && pl.cmds[0].args.empty()) {
    if (background) {
      return 0;
    }
    apply_assigns(pl.cmds[0], false);
    return 0;
  }

  if (!background && pl.cmds.size() == 1 && !pl.cmds[0].args.empty() &&
      !S().plain() && sh_is_function(pl.cmds[0].args[0])) {
    return invoke_shell(pl.cmds[0], call_function_fn);
  }

  if (!background && pl.cmds.size() == 1 && !pl.cmds[0].args.empty() &&
      is_builtin(pl.cmds[0].args[0])) {
    return run_pipeline_foreground_builtin(pl.cmds[0]);
  }

  int n = (int)pl.cmds.size();
  int pipes[kPipeMax][2];
  pid_t pids[kPipeMax];
  pid_t pgid = 0;
  const bool job_ctl = S().interactive();
  for (int i = 0; i < n - 1; i++) {
    if (pipe(pipes[i]) != 0) {
      out_err("sh: pipe failed\n");
      return 1;
    }
  }

  for (int i = 0; i < n; i++) {
    pid_t pid = fork();
    if (pid < 0) {
      out_err("sh: fork failed\n");
      return 1;
    }
    if (pid == 0) {
      if (job_ctl) {
        /* Put every pipeline member in one process group. */
        pid_t want = pgid != 0 ? pgid : getpid();
        (void)setpgid(0, want);
        if (!background) {
          (void)tcsetpgrp(STDIN_FILENO, want);
        }
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGQUIT, SIG_DFL);
        (void)signal(SIGTSTP, SIG_DFL);
        (void)signal(SIGTTIN, SIG_DFL);
        (void)signal(SIGTTOU, SIG_DFL);
      }
      if (i > 0) {
        if (dup2(pipes[i - 1][0], 0) < 0) {
          _exit(1);
        }
      }
      if (i < n - 1) {
        if (dup2(pipes[i][1], 1) < 0) {
          _exit(1);
        }
      }
      for (int j = 0; j < n - 1; j++) {
        close(pipes[j][0]);
        close(pipes[j][1]);
      }
      if (pl.cmds[i].args.empty()) {
        apply_assigns(pl.cmds[i], false);
        _exit(0);
      }
      if (!S().plain() && sh_is_function(pl.cmds[i].args[0])) {
        apply_assigns(pl.cmds[i], false);
        if (apply_redirs(pl.cmds[i]) != 0) {
          _exit(1);
        }
        _exit(sh_call_function(pl.cmds[i].args) & 0xff);
      }
      if (is_builtin(pl.cmds[i].args[0])) {
        apply_assigns(pl.cmds[i], false);
        if (apply_redirs(pl.cmds[i]) != 0) {
          _exit(1);
        }
        _exit(run_builtin(pl.cmds[i]) & 0xff);
      }
      run_external_child(pl.cmds[i]);
    }
    if (job_ctl) {
      if (pgid == 0) {
        pgid = pid;
      }
      (void)setpgid(pid, pgid);
    }
    pids[i] = pid;
  }

  for (int j = 0; j < n - 1; j++) {
    close(pipes[j][0]);
    close(pipes[j][1]);
  }

  if (background) {
    std::vector<pid_t> v(pids, pids + n);
    (void)register_job(std::move(v), pipeline_cmd_str(pl), pgid, false);
    return 0;
  }

  if (job_ctl) {
    give_terminal(pgid);
  }

  int status = 0;
  bool stopped = false;
  bool saw_int = false;
  for (int i = 0; i < n; i++) {
    int st = 0;
    pid_t got = waitpid(pids[i], &st, job_ctl ? WUNTRACED : 0);
    if (got != pids[i]) {
      status = 1;
      continue;
    }
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGINT) {
      saw_int = true;
    }
    report_child_signal(st);
    if (job_ctl && job_stopped_status(st)) {
      stopped = true;
      status = st;
      /* Remaining pipeline members stay in the job table. */
      std::vector<pid_t> live;
      for (int k = i; k < n; k++) {
        live.push_back(pids[k]);
      }
      (void)register_job(std::move(live), pipeline_cmd_str(pl), pgid, true);
      break;
    }
    status = shell_status(st);
  }
  if (job_ctl) {
    take_terminal();
  }
  if (stopped) {
    return 0;
  }
  if (saw_int && S().interactive()) {
    outs("^C\n");
  }
  return status;
}

/* Run a &&/|| list in a child (used when backgrounding a multi-pipeline list). */
int run_list_foreground(CmdList& list);

int run_list(CmdList& list) {
  if (list.background) {
    if (list.elems.size() == 1) {
      return run_pipeline(list.elems[0].pl, true);
    }
    pid_t pid = fork();
    if (pid < 0) {
      out_err("sh: fork failed\n");
      return 1;
    }
    if (pid == 0) {
      list.background = false;
      _exit(run_list_foreground(list) & 0xff);
    }
    (void)register_job({pid}, list_cmd_str(list));
    return 0;
  }
  return run_list_foreground(list);
}

int run_list_foreground(CmdList& list) {
  int status = 0;
  for (size_t i = 0; i < list.elems.size(); i++) {
    ListElem& e = list.elems[i];
    if (i > 0) {
      if (e.join_op == TOK_ANDAND && !cmd_succeeded(status)) {
        continue;
      }
      if (e.join_op == TOK_OROR && cmd_succeeded(status)) {
        continue;
      }
    }
    status = run_pipeline(e.pl, false);
    S().set_status(status);
  }
  return status;
}

int split_semicolons(char* line, std::vector<char*>& segs) {
  segs.clear();
  char* start = line;
  int in_sq = 0, in_dq = 0;
  for (char* p = line;; p++) {
    char c = *p;
    if (c == '\0') {
      segs.push_back(start);
      break;
    }
    if (!in_dq && c == '\'') {
      in_sq = !in_sq;
      continue;
    }
    if (!in_sq && c == '"') {
      in_dq = !in_dq;
      continue;
    }
    if (!in_sq && !in_dq && c == ';') {
      *p = '\0';
      segs.push_back(start);
      start = p + 1;
    }
  }
  return (int)segs.size();
}

int run_line(char* line) {
  reap_jobs(true);
  std::vector<char*> segs;
  int nseg = split_semicolons(line, segs);
  int last = S().status();
  for (int s = 0; s < nseg; s++) {
    std::vector<Tok> toks;
    int ntok = tokenize(segs[s], toks);
    if (ntok < 0) {
      last = 1;
      S().set_status(last);
      continue;
    }
    if (ntok == 0) {
      continue;
    }
    CmdList list;
    if (parse_list(toks, ntok, &list) != 0) {
      last = 1;
    } else {
      last = run_list(list);
    }
    S().set_status(last);
  }
  return last;
}

void init_vars() {
  S().vars.clear();
  if (environ != nullptr) {
    for (char** ep = environ; *ep != nullptr; ++ep) {
      const char* eq = strchr(*ep, '=');
      if (eq == nullptr || eq == *ep) {
        continue;
      }
      std::string name(*ep, static_cast<size_t>(eq - *ep));
      std::string value(eq + 1);
      if (name.size() < kNameMax && value.size() < kValMax) {
        Var& v = S().vars[name];
        v.value = std::move(value);
        v.exported = true;
      }
    }
  }
  const char* path = getenv("PATH");
  const char* home = getenv("HOME");
  const char* user = getenv("USER");
  (void)set_var("PATH", path != nullptr && path[0] != '\0' ? path : "/bin:/usr/bin",
                true);
  (void)set_var("HOME", home != nullptr && home[0] != '\0' ? home : "/", true);
  if (user != nullptr && user[0] != '\0') {
    (void)set_var("USER", user, true);
  }
  const char* logname = getenv("LOGNAME");
  if (logname != nullptr && logname[0] != '\0') {
    (void)set_var("LOGNAME", logname, true);
  }
  char cwd[512];
  if (getcwd(cwd, sizeof(cwd)) != nullptr) {
    (void)set_var("PWD", cwd, true);
  } else {
    (void)set_var("PWD", "/", true);
  }
  struct utsname uts{};
  if (uname(&uts) == 0 && uts.nodename[0] != '\0') {
    (void)set_var("HOSTNAME", uts.nodename, true);
  } else {
    (void)set_var("HOSTNAME", "daveos", true);
  }
  if (getenv("IFS") == nullptr) {
    (void)set_var("IFS", " \t\n", false);
  }
  const char* ps1 = geteuid() == 0
                        ? "\\[\\e[1;31m\\]\\u@\\h\\[\\e[0m\\]:\\[\\e[1;34m\\]\\w"
                          "\\[\\e[0m\\]\\$ "
                        : "\\[\\e[1;32m\\]\\u@\\h\\[\\e[0m\\]:\\[\\e[1;34m\\]\\w"
                          "\\[\\e[0m\\]\\$ ";
  if (getenv("PS1") == nullptr) {
    (void)set_var("PS1", ps1, false);
  }
}

int run_script(const char* cmd) { return sh_exec_text(cmd) & 0xff; }

int run_file(const char* path) {
  std::string text;
  if (read_whole(path, &text) != 0) {
    errf("sh: {}: cannot open\n", path);
    return 1;
  }
  return sh_exec_text(text) & 0xff;
}

}  // namespace

void sh_outs(const char* s) { outs(s); }
void sh_outc(char c) { outc(c); }
void sh_err(const char* s) { out_err(s); }
void sh_err(const std::string& s) { out_err(s); }

bool sh_is_interactive() { return S().interactive(); }
void sh_set_interactive(bool on) { S().set_interactive(on); }
int sh_status() { return S().status(); }
void sh_set_status(int status) { S().set_status(status); }
int sh_flow() { return static_cast<int>(S().flow()); }
int sh_flow_status() { return S().flow_status(); }
void sh_set_flow(int flow, int status) {
  S().set_flow(static_cast<Flow>(flow), status);
}
void sh_clear_flow() { S().clear_flow(); }

bool sh_consume_loop_flow() {
  if (static_cast<int>(S().flow()) != SH_FLOW_BREAK && static_cast<int>(S().flow()) != SH_FLOW_CONTINUE) {
    return false;
  }
  if (S().break_n() <= 1) {
    S().clear_flow();
    S().set_break_n(1);
    return true;
  }
  S().set_break_n(S().break_n() - 1);
  return false;
}

bool sh_in_cond() { return S().in_cond(); }
void sh_set_cond(bool on) { S().set_cond(on); }
bool sh_errexit() { return S().errexit(); }

std::string sh_get_var(const std::string& name) { return get_var(name); }
int sh_set_var(const std::string& name, const std::string& value, bool exp) {
  return set_var(name, value, exp);
}
void sh_unset_var(const std::string& name) { unset_var(name); }

void sh_save_pos() { S().pos_stack.push_back(S().pos); }
void sh_restore_pos() {
  if (!S().pos_stack.empty()) {
    S().pos = std::move(S().pos_stack.back());
    S().pos_stack.pop_back();
  }
}
void sh_set_pos(const std::vector<std::string>& args) { S().pos = args; }
std::vector<std::string> sh_positional() { return S().pos; }

void sh_scope_push() {
  S().scopes.emplace_back();
  S().enter_func();
}
void sh_scope_pop() {
  if (S().func_depth() > 0) {
    S().leave_func();
  }
  if (S().scopes.empty()) {
    return;
  }
  std::vector<SavedVar> scope = std::move(S().scopes.back());
  S().scopes.pop_back();
  for (size_t i = scope.size(); i-- > 0;) {
    if (!scope[i].existed) {
      S().vars.erase(scope[i].name);
    } else {
      S().vars[scope[i].name] = scope[i].var;
    }
  }
  rebuild_environ();
}
int sh_func_depth() { return S().func_depth(); }
int sh_source_depth() { return S().source_depth(); }
void sh_source_enter() { S().enter_source(); }
void sh_source_leave() {
  if (S().source_depth() > 0) {
    S().leave_source();
  }
}

int sh_run_line(char* line) { return run_line(line); }

void sh_expand_words(const std::string& text, std::vector<std::string>& out) {
  std::vector<Tok> toks;
  tokenize(text.c_str(), toks);
  for (const Tok& t : toks) {
    if (t.kind == TOK_WORD) {
      out.push_back(t.text);
    }
  }
}

std::string sh_capture(const std::string& cmd) {
  int fds[2];
  if (pipe(fds) != 0) {
    return {};
  }
  std::fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return {};
  }
  if (pid == 0) {
    if (dup2(fds[1], 1) < 0) {
      _exit(1);
    }
    close(fds[0]);
    close(fds[1]);
    S().jobs.clear();
    S().set_interactive(false);
    S().clear_flow();
    int st = sh_exec_text(cmd);
    _exit(st & 0xff);
  }
  close(fds[1]);
  std::string out;
  char buf[256];
  while (out.size() < (1u << 20)) {
    ssize_t n = read(fds[0], buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    out.append(buf, static_cast<size_t>(n));
  }
  close(fds[0]);
  int st = 0;
  (void)waitpid(pid, &st, 0);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
    out.pop_back();
  }
  return out;
}

long sh_arith(const std::string& expr, bool* ok) {
  return arith_eval(expr.c_str(), ok);
}

bool sh_is_builtin(const std::string& name) { return is_builtin(name); }

void sh_list_builtins(std::vector<std::string>& out) {
  for (const Builtin& b : k_builtins) {
    out.emplace_back(b.name);
  }
}

void sh_list_aliases(std::vector<std::string>& out) {
  for (const auto& kv : S().aliases) {
    out.push_back(kv.first);
  }
}

bool sh_lookup_alias(const std::string& name, std::string* value) {
  auto it = S().aliases.find(name);
  if (it == S().aliases.end()) {
    return false;
  }
  if (value != nullptr) {
    *value = it->second;
  }
  return true;
}

void sh_job_add(int pid, const std::string& cmd) {
  (void)register_job({static_cast<pid_t>(pid)}, cmd);
}

std::string sh_find_on_path(const std::string& name) { return find_on_path(name); }

const CompSpec* lookup_compspec(const std::string& cmd) {
  auto it = S().compspecs.find(cmd);
  if (it != S().compspecs.end()) {
    return &it->second;
  }
  size_t slash = cmd.rfind('/');
  if (slash != std::string::npos && slash + 1 < cmd.size()) {
    it = S().compspecs.find(cmd.substr(slash + 1));
    if (it != S().compspecs.end()) {
      return &it->second;
    }
  }
  return nullptr;
}

void add_complete_line(std::vector<std::string>& out, std::string line) {
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.pop_back();
  }
  if (line.empty()) {
    return;
  }
  for (const std::string& e : out) {
    if (e == line) {
      return;
    }
  }
  out.push_back(std::move(line));
}

void split_complete_output(const std::string& text, std::vector<std::string>& out) {
  size_t i = 0;
  while (i < text.size()) {
    size_t j = text.find('\n', i);
    if (j == std::string::npos) {
      add_complete_line(out, text.substr(i));
      break;
    }
    add_complete_line(out, text.substr(i, j - i));
    i = j + 1;
  }
}

std::string capture_function_output(const std::vector<std::string>& args) {
  int fds[2];
  if (pipe(fds) != 0) {
    return {};
  }
  std::fflush(stdout);
  int saved = dup(1);
  if (saved < 0 || dup2(fds[1], 1) < 0) {
    if (saved >= 0) {
      close(saved);
    }
    close(fds[0]);
    close(fds[1]);
    return {};
  }
  close(fds[1]);
  (void)sh_call_function(args);
  std::fflush(stdout);
  (void)dup2(saved, 1);
  close(saved);
  std::string out;
  char buf[256];
  while (out.size() < (1u << 20)) {
    ssize_t n = read(fds[0], buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    out.append(buf, static_cast<size_t>(n));
  }
  close(fds[0]);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
    out.pop_back();
  }
  return out;
}

struct SavedCompVar {
  std::string name;
  bool existed = false;
  Var var;
};

SavedCompVar save_comp_var(const std::string& name) {
  SavedCompVar s;
  s.name = name;
  auto it = S().vars.find(name);
  if (it != S().vars.end()) {
    s.existed = true;
    s.var = it->second;
  }
  return s;
}

void restore_comp_var(const SavedCompVar& s) {
  if (!s.existed) {
    unset_var(s.name);
    return;
  }
  S().vars[s.name] = s.var;
  rebuild_environ();
}

bool sh_programmable_complete(const std::string& cmd, const std::string& cur,
                              const std::string& prev, const std::string& line,
                              size_t point, int cword,
                              std::vector<std::string>& out) {
  out.clear();
  const CompSpec* spec = lookup_compspec(cmd);
  if (spec == nullptr) {
    return false;
  }

  std::string words = cmd;
  if (!prev.empty() && prev != cmd) {
    words += ' ';
    words += prev;
  }
  if (!cur.empty() || cword > 0) {
    words += ' ';
    words += cur;
  }

  SavedCompVar saved[] = {
      save_comp_var("COMP_LINE"), save_comp_var("COMP_POINT"),
      save_comp_var("COMP_CWORD"), save_comp_var("COMP_WORDS"),
  };
  (void)set_var("COMP_LINE", line, true);
  (void)set_var("COMP_POINT", std::to_string(point), true);
  (void)set_var("COMP_CWORD", std::to_string(cword), true);
  (void)set_var("COMP_WORDS", words, true);

  if (spec->kind == CompSpec::Kind::Words) {
    std::string curw;
    for (size_t i = 0; i <= spec->value.size(); i++) {
      char c = i < spec->value.size() ? spec->value[i] : ' ';
      if (c == ' ' || c == '\t') {
        if (!curw.empty() &&
            (cur.empty() || curw.compare(0, cur.size(), cur) == 0)) {
          add_complete_line(out, curw);
        }
        curw.clear();
      } else {
        curw.push_back(c);
      }
    }
  } else if (spec->kind == CompSpec::Kind::Function) {
    std::vector<std::string> args;
    args.push_back(spec->value);
    args.push_back(cmd);
    args.push_back(cur);
    args.push_back(prev);
    split_complete_output(capture_function_output(args), out);
  } else {
    std::string run = spec->value;
    run += ' ';
    run += complete_quote(cmd);
    run += ' ';
    run += complete_quote(cur);
    run += ' ';
    run += complete_quote(prev);
    split_complete_output(sh_capture(run), out);
  }

  for (const SavedCompVar& s : saved) {
    restore_comp_var(s);
  }
  std::sort(out.begin(), out.end());
  return true;
}

static bool line_blank(const std::string& s) {
  for (char c : s) {
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
      return false;
    }
  }
  return true;
}

/* Read and run a startup file for a login shell. A missing or unreadable
 * file is skipped silently, as POSIX specifies. A non-zero status does not
 * stop the shell; `exit` inside the file still exits. */
void source_login_file(const std::string& path) {
  std::string text;
  if (read_whole(path.c_str(), &text) != 0) {
    return;
  }
  S().enter_source();
  (void)sh_exec_text(text);
  S().leave_source();
  if (static_cast<int>(S().flow()) == SH_FLOW_RETURN) {
    S().clear_flow();
  }
}

void source_login_profiles() {
  source_login_file("/etc/profile");
  const char* home = getenv("HOME");
  if (home != nullptr && home[0] != '\0') {
    source_login_file(std::string(home) + "/.profile");
  }
}

void install_default_completions() {
  if (S().compspecs.find("subspacedump") == S().compspecs.end()) {
    CompSpec spec;
    spec.kind = CompSpec::Kind::Command;
    spec.value = "subspacedump --complete";
    S().compspecs["subspacedump"] = spec;
  }
  source_login_file("/etc/sh_complete");
}

static int sh_main_body(int argc, char** argv) {
  S().set_arg0((argc > 0 && argv[0] != nullptr) ? argv[0] : "sh");

  /* A login shell has argv[0] starting with '-' (login(1) execs it that
   * way), or is started with -l / --login. Strip those flags so the rest
   * of the argument handling sees the usual sh arguments. */
  bool login = argc > 0 && argv[0] != nullptr && argv[0][0] == '-';
  std::vector<char*> args;
  for (int i = 0; i < argc; i++) {
    if (i > 0 && argv[i] != nullptr &&
        (std::strcmp(argv[i], "-l") == 0 || std::strcmp(argv[i], "--login") == 0)) {
      login = true;
      continue;
    }
    args.push_back(argv[i]);
  }
  argc = static_cast<int>(args.size());
  argv = args.data();

  init_vars();
  if (login) {
    source_login_profiles();
  }

  if (argc >= 3 && std::strcmp(argv[1], "-c") == 0) {
    if (argc >= 4 && argv[3] != nullptr) {
      S().set_arg0(argv[3]);
    }
    for (int i = 4; i < argc; i++) {
      if (argv[i] != nullptr) {
        S().pos.emplace_back(argv[i]);
      }
    }
    return run_script(argv[2]);
  }
  if (argc >= 2 && argv[1] != nullptr && argv[1][0] != '-') {
    S().set_arg0(argv[1]);
    for (int i = 2; i < argc; i++) {
      if (argv[i] != nullptr) {
        S().pos.emplace_back(argv[i]);
      }
    }
    return run_file(argv[1]);
  }

  S().set_interactive(true);
  install_default_completions();
  /* Job-control shell: ignore tty stop and ^C/^\; line editor handles ^C. */
  (void)signal(SIGINT, SIG_IGN);
  (void)signal(SIGQUIT, SIG_IGN);
  (void)signal(SIGTSTP, SIG_IGN);
  (void)signal(SIGTTIN, SIG_IGN);
  (void)signal(SIGTTOU, SIG_IGN);
  (void)setpgid(0, 0); /* no-op if session leader; keeps getpgrp defined */
  take_terminal();
  std::println("DaveOS sh — tab completes, help lists builtins");
  std::string acc;
  for (;;) {
    reap_jobs(true);
    char cwd[512];
    if (getcwd(cwd, sizeof(cwd)) != nullptr) {
      (void)set_var("PWD", cwd, true);
    }
    std::string line;
    int rc = sh_edit_line(line, !acc.empty());
    if (rc < 0) {
      outs("\n");
      break;
    }
    if (rc > 0) {
      acc.clear();
      continue;
    }
    if (!acc.empty()) {
      acc.push_back('\n');
    }
    acc += line;
    if (sh_needs_more(acc)) {
      continue;
    }
    std::string expanded;
    std::string herr;
    int hr = sh_history_expand(acc, expanded, herr);
    if (hr < 0) {
      sh_err(herr);
      acc.clear();
      continue;
    }
    if (hr > 0) {
      outs(expanded.c_str());
      outc('\n');
      acc.swap(expanded);
    }
    if (!line_blank(acc)) {
      sh_history_add(acc);
    }
    if (hr == 2) {
      acc.clear();
      continue;
    }
    (void)sh_exec_text(acc);
    acc.clear();
  }
  return S().status() & 0xff;
}

namespace daveos::sh {

Shell& Shell::get() {
  static Shell shell;
  return shell;
}

void Shell::set_flow(Flow f, int st) {
  flow_ = f;
  flow_status_ = st;
}

bool Shell::consume_loop_flow() { return ::sh_consume_loop_flow(); }

void Shell::outs(const char* s) { ::sh_outs(s); }
void Shell::outc(char c) { ::sh_outc(c); }
void Shell::err(const char* s) { ::sh_err(s); }
void Shell::err(const std::string& s) { ::sh_err(s); }

void Shell::init_vars() { /* sh_main_body calls the TU-local init_vars() */ }
void Shell::rebuild_environ() { /* driven by set_var / unset_var */ }

std::string Shell::get_var(const std::string& name) const {
  return ::sh_get_var(name);
}
int Shell::set_var(const std::string& name, const std::string& value, bool exp) {
  return ::sh_set_var(name, value, exp);
}
void Shell::unset_var(const std::string& name) { ::sh_unset_var(name); }

void Shell::save_pos() { ::sh_save_pos(); }
void Shell::restore_pos() { ::sh_restore_pos(); }
void Shell::set_pos(const std::vector<std::string>& args) { ::sh_set_pos(args); }

void Shell::scope_push() { ::sh_scope_push(); }
void Shell::scope_pop() { ::sh_scope_pop(); }

int Shell::run_line(char* line) { return ::sh_run_line(line); }
int Shell::exec_text(const std::string& text) { return ::sh_exec_text(text); }
bool Shell::needs_more(const std::string& text) const {
  return ::sh_needs_more(text);
}
void Shell::expand_words(const std::string& text,
                         std::vector<std::string>& out) {
  ::sh_expand_words(text, out);
}
std::string Shell::capture(const std::string& cmd) {
  return ::sh_capture(cmd);
}
long Shell::arith(const std::string& expr, bool* ok) {
  return ::sh_arith(expr, ok);
}

bool Shell::is_builtin(const std::string& name) const {
  return ::sh_is_builtin(name);
}
void Shell::list_builtins(std::vector<std::string>& out) const {
  ::sh_list_builtins(out);
}
void Shell::list_aliases(std::vector<std::string>& out) const {
  ::sh_list_aliases(out);
}
bool Shell::lookup_alias(const std::string& name, std::string* value) const {
  return ::sh_lookup_alias(name, value);
}

bool Shell::is_function(const std::string& name) const {
  return ::sh_is_function(name);
}
void Shell::list_functions(std::vector<std::string>& out) const {
  ::sh_list_functions(out);
}
int Shell::call_function(const std::vector<std::string>& args) {
  return ::sh_call_function(args);
}

std::string Shell::find_on_path(const std::string& name) const {
  return ::sh_find_on_path(name);
}

int Shell::run_script(const char* cmd) { return ::sh_exec_text(cmd) & 0xff; }
int Shell::run_file(const char* path) {
  /* Real path is sh_main_body → TU-local run_file; keep private API wired. */
  char arg0[] = "sh";
  char* argv[] = {arg0, const_cast<char*>(path), nullptr};
  return ::sh_main_body(2, argv);
}

int Shell::edit_line(std::string& line, bool secondary) {
  return ::sh_edit_line(line, secondary);
}

int Shell::run(int argc, char** argv) { return ::sh_main_body(argc, argv); }

}  // namespace daveos::sh

int main(int argc, char** argv) {
  return daveos::sh::Shell::get().run(argc, argv);
}
