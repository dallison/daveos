/*
 * Compound commands, functions, and multi-line scripts for /bin/sh.
 *
 * if/then/else/elif/fi, while/until/do/done, for/in/do/done, { },
 * name() { }, ((arith)), and background of those forms.
 */
#include "sh_priv.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

enum class Ck { If, Loop, Brace, Func };

enum class Tk {
  End,
  Word,
  Semi,
  Amp,
  AndAnd,
  OrOr,
  Pipe,
  Other
};

struct Tok {
  Tk k = Tk::End;
  std::string word;
  size_t begin = 0;
  size_t end = 0;
  bool cmd = false;
  bool bare = false;
};

bool is_ident_start(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool is_ident_char(char c) {
  return is_ident_start(c) || (c >= '0' && c <= '9');
}

bool is_ident(const std::string& s) {
  if (s.empty() || !is_ident_start(s[0])) {
    return false;
  }
  for (char c : s) {
    if (!is_ident_char(c)) {
      return false;
    }
  }
  return true;
}

bool is_func_token(const std::string& w) {
  if (w.size() < 3 || w[w.size() - 2] != '(' || w.back() != ')') {
    return false;
  }
  return is_ident(w.substr(0, w.size() - 2));
}

std::string func_name_of(const std::string& w) {
  if (is_func_token(w)) {
    return w.substr(0, w.size() - 2);
  }
  return w;
}

bool is_op_start(char c) {
  return c == ';' || c == '&' || c == '|' || c == '<' || c == '>' || c == '\n';
}

struct Lex {
  const std::string& s;
  size_t i = 0;
  bool cmd = true;
  bool unclosed = false;

  explicit Lex(const std::string& in, size_t at = 0) : s(in), i(at) {}

  size_t pos() const { return i; }

  void rewind(size_t at, bool cmd_flag) {
    i = at;
    cmd = cmd_flag;
  }

  void skip_sq() {
    i++;
    while (i < s.size() && s[i] != '\'') {
      i++;
    }
    if (i < s.size()) {
      i++;
    } else {
      unclosed = true;
    }
  }

  void skip_dq() {
    i++;
    while (i < s.size() && s[i] != '"') {
      if (s[i] == '\\' && i + 1 < s.size()) {
        i += 2;
        continue;
      }
      if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '(') {
        if (!skip_paren()) {
          return;
        }
        continue;
      }
      i++;
    }
    if (i < s.size()) {
      i++;
    } else {
      unclosed = true;
    }
  }

  void skip_bt() {
    i++;
    while (i < s.size() && s[i] != '`') {
      if (s[i] == '\\' && i + 1 < s.size()) {
        i += 2;
        continue;
      }
      i++;
    }
    if (i < s.size()) {
      i++;
    } else {
      unclosed = true;
    }
  }

  bool skip_paren() {
    if (i + 1 >= s.size() || s[i] != '$' || s[i + 1] != '(') {
      return false;
    }
    i += 2;
    int depth = 1;
    while (i < s.size() && depth > 0) {
      if (s[i] == '\'') {
        skip_sq();
        continue;
      }
      if (s[i] == '"') {
        skip_dq();
        continue;
      }
      if (s[i] == '`') {
        skip_bt();
        continue;
      }
      if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '(') {
        if (!skip_paren()) {
          return false;
        }
        continue;
      }
      if (s[i] == '(') {
        depth++;
      } else if (s[i] == ')') {
        depth--;
      }
      i++;
    }
    if (depth != 0) {
      unclosed = true;
      return false;
    }
    return true;
  }

  /* Read a word. i is at the first character. */
  std::string read_word(bool* quoted) {
    std::string out;
    *quoted = false;
    while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' &&
           !is_op_start(s[i])) {
      char c = s[i];
      if ((c == '{' || c == '}') && out.empty() && !*quoted) {
        out.push_back(c);
        i++;
        break;
      }
      if (c == '\'') {
        *quoted = true;
        i++;
        while (i < s.size() && s[i] != '\'') {
          out.push_back(s[i++]);
        }
        if (i < s.size()) {
          i++;
        } else {
          unclosed = true;
        }
        continue;
      }
      if (c == '"') {
        *quoted = true;
        i++;
        while (i < s.size() && s[i] != '"') {
          if (s[i] == '\\' && i + 1 < s.size()) {
            out.push_back(s[++i]);
            i++;
            continue;
          }
          if (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '(') {
            size_t b = i;
            if (!skip_paren()) {
              break;
            }
            out.append(s, b, i - b);
            continue;
          }
          out.push_back(s[i++]);
        }
        if (i < s.size() && s[i] == '"') {
          i++;
        } else {
          unclosed = true;
        }
        continue;
      }
      if (c == '\\') {
        i++;
        if (i < s.size()) {
          out.push_back(s[i++]);
        }
        continue;
      }
      if (c == '`') {
        size_t b = i;
        skip_bt();
        out.append(s, b, i - b);
        continue;
      }
      if (c == '$' && i + 1 < s.size() && s[i + 1] == '(') {
        size_t b = i;
        if (!skip_paren()) {
          break;
        }
        out.append(s, b, i - b);
        continue;
      }
      out.push_back(s[i++]);
    }
    return out;
  }

  void consume_redirect_word() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
      i++;
    }
    if (i >= s.size() || is_op_start(s[i])) {
      return;
    }
    bool q = false;
    (void)read_word(&q);
  }

  Tok next() {
    size_t guard = i;
    for (;;) {
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) {
        i++;
      }
      Tok t;
      t.begin = i;
      t.cmd = cmd;
      if (i >= s.size()) {
        t.k = Tk::End;
        t.end = i;
        return t;
      }
      /* After normalize(), newlines are ';', so a comment ends at ';'.
       * Real comments are stripped in normalize() before that rewrite. */
      if (s[i] == '#' && cmd) {
        while (i < s.size() && s[i] != ';') {
          i++;
        }
        continue;
      }
      if (s[i] == ';' ) {
        i++;
        t.k = Tk::Semi;
        t.end = i;
        cmd = true;
        return t;
      }
      if (s[i] == '&' && i + 1 < s.size() && s[i + 1] == '&') {
        i += 2;
        t.k = Tk::AndAnd;
        t.end = i;
        cmd = true;
        return t;
      }
      if (s[i] == '|' && i + 1 < s.size() && s[i + 1] == '|') {
        i += 2;
        t.k = Tk::OrOr;
        t.end = i;
        cmd = true;
        return t;
      }
      if (s[i] == '|') {
        i++;
        t.k = Tk::Pipe;
        t.end = i;
        cmd = true;
        return t;
      }
      if (s[i] == '&' && i + 1 < s.size() && s[i + 1] == '>') {
        i += 2;
        if (i < s.size() && s[i] == '>') {
          i++;
        }
        consume_redirect_word();
        t.k = Tk::Other;
        t.end = i;
        cmd = false;
        return t;
      }
      if (s[i] == '&') {
        i++;
        t.k = Tk::Amp;
        t.end = i;
        cmd = true;
        return t;
      }
      if (s[i] == '<' || s[i] == '>') {
        if (s[i] == '>' && i + 1 < s.size() && (s[i + 1] == '>' || s[i + 1] == '&')) {
          i += 2;
        } else {
          i++;
        }
        consume_redirect_word();
        t.k = Tk::Other;
        t.end = i;
        cmd = false;
        return t;
      }
      bool quoted = false;
      t.word = read_word(&quoted);
      t.k = Tk::Word;
      t.end = i;
      t.bare = !quoted;
      bool assign = false;
      if (t.bare && is_ident_start(t.word.empty() ? '\0' : t.word[0])) {
        size_t k = 1;
        while (k < t.word.size() && is_ident_char(t.word[k])) {
          k++;
        }
        assign = k < t.word.size() && t.word[k] == '=';
      }
      cmd = assign;
      if (i == guard) {
        i++;
        t.end = i;
      }
      return t;
    }
  }
};

std::string normalize(std::string_view in, bool* unclosed) {
  std::string o;
  *unclosed = false;
  for (size_t i = 0; i < in.size();) {
    char c = in[i];
    if (c == '\\' && i + 1 < in.size() && in[i + 1] == '\n') {
      i += 2;
      continue;
    }
    /* Strip line comments before rewriting '\n' to ';'.  Otherwise a ';'
     * inside `# …; use: nc` becomes a command separator (rcS boot noise). */
    if (c == '#') {
      bool word_start = o.empty() || o.back() == ' ' || o.back() == '\t' ||
                        o.back() == ';' || o.back() == '&' || o.back() == '|' ||
                        o.back() == '<' || o.back() == '>' || o.back() == '\n';
      if (word_start) {
        while (i < in.size() && in[i] != '\n') {
          i++;
        }
        continue;
      }
    }
    if (c == '\'') {
      o.push_back(c);
      i++;
      bool closed = false;
      while (i < in.size()) {
        o.push_back(in[i]);
        if (in[i] == '\'') {
          closed = true;
          i++;
          break;
        }
        i++;
      }
      if (!closed) {
        *unclosed = true;
      }
      continue;
    }
    if (c == '"') {
      o.push_back(c);
      i++;
      bool closed = false;
      while (i < in.size()) {
        if (in[i] == '\\' && i + 1 < in.size()) {
          o.push_back(in[i]);
          o.push_back(in[i + 1]);
          i += 2;
          continue;
        }
        o.push_back(in[i]);
        if (in[i] == '"') {
          closed = true;
          i++;
          break;
        }
        i++;
      }
      if (!closed) {
        *unclosed = true;
      }
      continue;
    }
    if (c == '`') {
      o.push_back(c);
      i++;
      bool closed = false;
      while (i < in.size()) {
        if (in[i] == '\\' && i + 1 < in.size()) {
          o.push_back(in[i]);
          o.push_back(in[i + 1]);
          i += 2;
          continue;
        }
        o.push_back(in[i]);
        if (in[i] == '`') {
          closed = true;
          i++;
          break;
        }
        i++;
      }
      if (!closed) {
        *unclosed = true;
      }
      continue;
    }
    if (c == '$' && i + 1 < in.size() && in[i + 1] == '(') {
      int depth = 1;
      o.push_back(c);
      o.push_back(in[i + 1]);
      i += 2;
      while (i < in.size() && depth > 0) {
        o.push_back(in[i]);
        if (in[i] == '(') {
          depth++;
        } else if (in[i] == ')') {
          depth--;
        }
        i++;
      }
      if (depth != 0) {
        *unclosed = true;
      }
      continue;
    }
    if (c == '\n') {
      o.push_back(';');
      i++;
      continue;
    }
    o.push_back(c);
    i++;
  }
  return o;
}

bool trailing_continuation(const std::string& s) {
  size_t n = 0;
  size_t i = s.size();
  while (i > 0 && s[i - 1] == '\\') {
    n++;
    i--;
  }
  return n % 2 == 1;
}

struct StmtEnd {
  size_t end = 0;
  bool background = false;
  bool incomplete = false;
  bool closer = false;
};

void note_keyword(std::vector<Ck>& st, const Tok& t, bool* closed_outer) {
  *closed_outer = false;
  if (t.k != Tk::Word || !t.cmd || !t.bare) {
    return;
  }
  if (t.word == "if") {
    st.push_back(Ck::If);
  } else if (t.word == "while" || t.word == "until" || t.word == "for") {
    st.push_back(Ck::Loop);
  } else if (t.word == "{") {
    st.push_back(Ck::Brace);
  } else if (t.word == "function" || is_func_token(t.word)) {
    st.push_back(Ck::Func);
  } else if (t.word == "fi") {
    if (!st.empty() && st.back() == Ck::If) {
      st.pop_back();
      *closed_outer = st.empty();
    }
  } else if (t.word == "done") {
    if (!st.empty() && st.back() == Ck::Loop) {
      st.pop_back();
      *closed_outer = st.empty();
    }
  } else       if (t.word == "}") {
        bool popped = false;
        if (!st.empty() && st.back() == Ck::Brace) {
          st.pop_back();
          popped = true;
        }
        if (!st.empty() && st.back() == Ck::Func) {
          st.pop_back();
          popped = true;
        }
        *closed_outer = popped && st.empty();
      }
}

StmtEnd statement_end(const std::string& s, size_t begin) {
  Lex lex(s, begin);
  std::vector<Ck> st;
  bool any = false;
  StmtEnd r;
  r.end = begin;
  while (true) {
    size_t save_i = lex.pos();
    bool save_cmd = lex.cmd;
    Tok t = lex.next();
    if (t.k == Tk::End) {
      r.end = s.size();
      r.incomplete = !st.empty() || lex.unclosed;
      return r;
    }
    if (st.empty() && any && (t.k == Tk::Semi || t.k == Tk::Amp)) {
      if (t.k == Tk::Amp) {
        r.background = true;
        r.end = t.end;
      } else {
        r.end = t.begin;
      }
      return r;
    }
    bool closed = false;
    note_keyword(st, t, &closed);
    any = true;
    r.end = t.end;
    if (closed && st.empty()) {
      size_t after = lex.pos();
      bool cmd_after = lex.cmd;
      Tok n = lex.next();
      if (n.k == Tk::Amp) {
        r.background = true;
        r.end = n.end;
        return r;
      }
      lex.rewind(after, cmd_after);
      (void)save_i;
      (void)save_cmd;
      r.end = t.end;
      r.closer = true;
      return r;
    }
    if (lex.pos() == save_i) {
      r.incomplete = true;
      r.end = s.size();
      return r;
    }
  }
}

bool ends_with_connector(const std::string& s) {
  Lex lex(s, 0);
  Tk last = Tk::End;
  for (;;) {
    Tok t = lex.next();
    if (t.k == Tk::End) {
      break;
    }
    last = t.k;
  }
  return last == Tk::AndAnd || last == Tk::OrOr || last == Tk::Pipe;
}

std::string trim_copy(std::string_view in) {
  size_t b = 0;
  while (b < in.size() && (in[b] == ' ' || in[b] == '\t' || in[b] == ';')) {
    b++;
  }
  size_t e = in.size();
  while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t' || in[e - 1] == ';')) {
    e--;
  }
  return std::string(in.substr(b, e - b));
}

struct Func {
  std::string body;
};

std::unordered_map<std::string, Func> g_funcs;

int exec_one(const std::string& stmt);

int run_background(const std::string& body) {
  pid_t pid = fork();
  if (pid < 0) {
    sh_err("sh: fork failed\n");
    return 1;
  }
  if (pid == 0) {
    sh_set_interactive(false);
    int st = exec_one(body);
    _exit(st & 0xff);
  }
  sh_job_add(static_cast<int>(pid), trim_copy(body));
  return 0;
}

struct Arm {
  std::string cond;
  std::string body;
  bool is_else = false;
};

int exec_if(const std::string& s) {
  Lex lex(s, 0);
  std::vector<Ck> st;
  std::vector<Arm> arms;
  Arm cur;
  int mode = 0; /* 0 cond, 1 body, 2 else */
  size_t mark = 0;
  bool saw_if = false;
  while (true) {
    Tok t = lex.next();
    if (t.k == Tk::End) {
      sh_err("sh: syntax error: unexpected end of if\n");
      return 1;
    }
    if (t.k == Tk::Word && t.cmd && t.bare) {
      if (t.word == "if") {
        st.push_back(Ck::If);
        if (!saw_if) {
          saw_if = true;
          mark = t.end;
          mode = 0;
        }
        continue;
      }
      if (t.word == "while" || t.word == "until" || t.word == "for") {
        st.push_back(Ck::Loop);
        continue;
      }
      if (t.word == "{") {
        st.push_back(Ck::Brace);
        continue;
      }
      if (t.word == "function" || is_func_token(t.word)) {
        st.push_back(Ck::Func);
        continue;
      }
      if (st.size() == 1 && st.back() == Ck::If) {
        if (t.word == "then" && mode == 0) {
          cur.cond = s.substr(mark, t.begin - mark);
          mode = 1;
          mark = t.end;
          continue;
        }
        if ((t.word == "elif" || t.word == "else") && mode == 1) {
          cur.body = s.substr(mark, t.begin - mark);
          cur.is_else = false;
          arms.push_back(cur);
          cur = Arm{};
          if (t.word == "else") {
            cur.is_else = true;
            mode = 2;
          } else {
            mode = 0;
          }
          mark = t.end;
          continue;
        }
        if (t.word == "fi") {
          if (mode == 0) {
            sh_err("sh: syntax error: if without then\n");
            return 1;
          }
          cur.body = s.substr(mark, t.begin - mark);
          arms.push_back(cur);
          break;
        }
      }
      if (t.word == "fi" && !st.empty() && st.back() == Ck::If) {
        st.pop_back();
        continue;
      }
      if (t.word == "done" && !st.empty() && st.back() == Ck::Loop) {
        st.pop_back();
        continue;
      }
      if (t.word == "}") {
        if (!st.empty() && st.back() == Ck::Brace) {
          st.pop_back();
        }
        if (!st.empty() && st.back() == Ck::Func) {
          st.pop_back();
        }
      }
    }
  }
  for (const Arm& arm : arms) {
    if (arm.is_else) {
      return sh_exec_text(arm.body);
    }
    sh_set_cond(true);
    int st = sh_exec_text(arm.cond);
    sh_set_cond(false);
    if (sh_flow() != SH_FLOW_NONE) {
      return st;
    }
    if (st == 0) {
      return sh_exec_text(arm.body);
    }
  }
  return 0;
}

int exec_while(const std::string& s, bool until) {
  Lex lex(s, 0);
  std::vector<Ck> st;
  size_t cond_b = 0;
  size_t cond_e = 0;
  size_t body_b = 0;
  size_t body_e = 0;
  bool in_body = false;
  bool ok = false;
  while (true) {
    Tok t = lex.next();
    if (t.k == Tk::End) {
      break;
    }
    if (!(t.k == Tk::Word && t.cmd && t.bare)) {
      continue;
    }
    if (t.word == "while" || t.word == "until" || t.word == "for") {
      st.push_back(Ck::Loop);
      if (st.size() == 1) {
        cond_b = t.end;
      }
      continue;
    }
    if (t.word == "if") {
      st.push_back(Ck::If);
      continue;
    }
    if (t.word == "{") {
      st.push_back(Ck::Brace);
      continue;
    }
    if (t.word == "function" || is_func_token(t.word)) {
      st.push_back(Ck::Func);
      continue;
    }
    if (t.word == "do" && st.size() == 1 && st.back() == Ck::Loop && !in_body) {
      cond_e = t.begin;
      body_b = t.end;
      in_body = true;
      continue;
    }
    if (t.word == "done" && st.size() == 1 && st.back() == Ck::Loop) {
      body_e = t.begin;
      ok = true;
      break;
    }
    if (t.word == "done" && !st.empty() && st.back() == Ck::Loop) {
      st.pop_back();
      continue;
    }
    if (t.word == "fi" && !st.empty() && st.back() == Ck::If) {
      st.pop_back();
      continue;
    }
    if (t.word == "}") {
      if (!st.empty() && st.back() == Ck::Brace) {
        st.pop_back();
      }
      if (!st.empty() && st.back() == Ck::Func) {
        st.pop_back();
      }
    }
  }
  if (!ok) {
    sh_err("sh: syntax error: missing do/done\n");
    return 1;
  }
  std::string cond = s.substr(cond_b, cond_e - cond_b);
  std::string body = s.substr(body_b, body_e - body_b);
  int last = 0;
  for (;;) {
    sh_set_cond(true);
    int cst = sh_exec_text(cond);
    sh_set_cond(false);
    if (sh_flow() == SH_FLOW_RETURN) {
      return cst;
    }
    bool go = cst == 0;
    if (until) {
      go = !go;
    }
    if (!go) {
      return last;
    }
    last = sh_exec_text(body);
    int f = sh_flow();
    if (f == SH_FLOW_BREAK || f == SH_FLOW_CONTINUE) {
      bool here = sh_consume_loop_flow();
      if (!here) {
        return last;
      }
      if (f == SH_FLOW_BREAK) {
        return last;
      }
      continue;
    }
    if (f == SH_FLOW_RETURN) {
      return last;
    }
  }
}

int exec_for(const std::string& s) {
  Lex lex(s, 0);
  Tok kw = lex.next();
  (void)kw;
  Tok name = lex.next();
  if (name.k != Tk::Word || !is_ident(name.word)) {
    sh_err("sh: syntax error: for name\n");
    return 1;
  }
  Tok n = lex.next();
  bool has_in = n.k == Tk::Word && n.bare && n.word == "in";
  size_t words_b = lex.pos();
  std::vector<Ck> st;
  st.push_back(Ck::Loop);
  size_t words_e = words_b;
  size_t body_b = 0;
  size_t body_e = 0;
  bool in_body = false;
  bool ok = false;
  if (!has_in && n.k == Tk::Word && n.word == "do") {
    body_b = n.end;
    in_body = true;
  }
  while (true) {
    Tok t = lex.next();
    if (t.k == Tk::End) {
      break;
    }
    if (!(t.k == Tk::Word && t.cmd && t.bare)) {
      continue;
    }
    if (t.word == "for" || t.word == "while" || t.word == "until") {
      st.push_back(Ck::Loop);
      continue;
    }
    if (t.word == "if") {
      st.push_back(Ck::If);
      continue;
    }
    if (t.word == "{") {
      st.push_back(Ck::Brace);
      continue;
    }
    if (t.word == "function" || is_func_token(t.word)) {
      st.push_back(Ck::Func);
      continue;
    }
    if (t.word == "do" && st.size() == 1 && !in_body) {
      words_e = t.begin;
      body_b = t.end;
      in_body = true;
      continue;
    }
    if (t.word == "done" && st.size() == 1) {
      body_e = t.begin;
      ok = true;
      break;
    }
    if (t.word == "done" && !st.empty() && st.back() == Ck::Loop) {
      st.pop_back();
      continue;
    }
    if (t.word == "fi" && !st.empty() && st.back() == Ck::If) {
      st.pop_back();
      continue;
    }
    if (t.word == "}") {
      if (!st.empty() && st.back() == Ck::Brace) {
        st.pop_back();
      }
      if (!st.empty() && st.back() == Ck::Func) {
        st.pop_back();
      }
    }
  }
  if (!ok) {
    sh_err("sh: syntax error: for without done\n");
    return 1;
  }
  std::vector<std::string> words;
  if (has_in) {
    sh_expand_words(s.substr(words_b, words_e - words_b), words);
  } else {
    words = sh_positional();
  }
  std::string body = s.substr(body_b, body_e - body_b);
  int last = 0;
  for (const std::string& w : words) {
    (void)sh_set_var(name.word, w, false);
    last = sh_exec_text(body);
    int f = sh_flow();
    if (f == SH_FLOW_BREAK || f == SH_FLOW_CONTINUE) {
      bool here = sh_consume_loop_flow();
      if (!here) {
        return last;
      }
      if (f == SH_FLOW_BREAK) {
        return last;
      }
      continue;
    }
    if (f == SH_FLOW_RETURN) {
      return last;
    }
  }
  return last;
}

int exec_brace(const std::string& s) {
  Lex lex(s, 0);
  Tok open = lex.next();
  if (open.word != "{") {
    sh_err("sh: syntax error: expected {\n");
    return 1;
  }
  std::vector<Ck> st;
  st.push_back(Ck::Brace);
  size_t body_b = open.end;
  size_t body_e = s.size();
  while (true) {
    Tok t = lex.next();
    if (t.k == Tk::End) {
      break;
    }
    bool closed = false;
    note_keyword(st, t, &closed);
    if (t.word == "}" && st.empty()) {
      body_e = t.begin;
      break;
    }
  }
  return sh_exec_text(s.substr(body_b, body_e - body_b));
}

int exec_arith_cmd(const std::string& s) {
  std::string t = trim_copy(s);
  if (t.size() < 4 || t[0] != '(' || t[1] != '(') {
    return 1;
  }
  if (t.size() < 4 || t[t.size() - 1] != ')' || t[t.size() - 2] != ')') {
    sh_err("sh: syntax error: ((\n");
    return 1;
  }
  std::string expr = t.substr(2, t.size() - 4);
  bool ok = true;
  long v = sh_arith(expr, &ok);
  if (!ok) {
    sh_err("sh: bad arithmetic\n");
    return 1;
  }
  return v != 0 ? 0 : 1;
}

bool define_function(const std::string& s) {
  Lex lex(s, 0);
  Tok a = lex.next();
  std::string name;
  if (a.k == Tk::Word && a.bare && a.word == "function") {
    Tok n = lex.next();
    if (n.k != Tk::Word) {
      return false;
    }
    name = func_name_of(n.word);
    Tok p = lex.next();
    if (p.k == Tk::Word && p.word == "()") {
      p = lex.next();
    }
    if (p.word != "{") {
      sh_err("sh: syntax error: function body\n");
      return true;
    }
    std::vector<Ck> st;
    st.push_back(Ck::Brace);
    size_t b = p.end;
    size_t e = s.size();
    while (true) {
      Tok t = lex.next();
      if (t.k == Tk::End) {
        break;
      }
      bool closed = false;
      note_keyword(st, t, &closed);
      if (t.word == "}" && st.empty()) {
        e = t.begin;
        break;
      }
    }
    if (!is_ident(name)) {
      sh_err("sh: bad function name\n");
      return true;
    }
    g_funcs[name] = Func{s.substr(b, e - b)};
    return true;
  }
  if (a.k == Tk::Word && a.bare && is_func_token(a.word)) {
    name = func_name_of(a.word);
    Tok p = lex.next();
    if (p.word != "{") {
      return false;
    }
    std::vector<Ck> st;
    st.push_back(Ck::Brace);
    size_t b = p.end;
    size_t e = s.size();
    while (true) {
      Tok t = lex.next();
      if (t.k == Tk::End) {
        break;
      }
      bool closed = false;
      note_keyword(st, t, &closed);
      if (t.word == "}" && st.empty()) {
        e = t.begin;
        break;
      }
    }
    g_funcs[name] = Func{s.substr(b, e - b)};
    return true;
  }
  return false;
}

bool is_control_start(const std::string& stmt) {
  std::string t = trim_copy(stmt);
  if (t.size() >= 2 && t[0] == '(' && t[1] == '(') {
    return true;
  }
  Lex lex(t, 0);
  Tok a = lex.next();
  if (a.k != Tk::Word || !a.bare) {
    return false;
  }
  if (a.word == "if" || a.word == "while" || a.word == "until" ||
      a.word == "for" || a.word == "{" || a.word == "function" ||
      is_func_token(a.word)) {
    return true;
  }
  return false;
}

int exec_one(const std::string& stmt) {
  std::string t = trim_copy(stmt);
  if (t.empty()) {
    return sh_status();
  }
  if (t.size() >= 2 && t[0] == '(' && t[1] == '(') {
    return exec_arith_cmd(t);
  }
  if (define_function(t)) {
    return 0;
  }
  Lex lex(t, 0);
  Tok a = lex.next();
  if (a.k == Tk::Word && a.bare) {
    if (a.word == "if") {
      return exec_if(t);
    }
    if (a.word == "while") {
      return exec_while(t, false);
    }
    if (a.word == "until") {
      return exec_while(t, true);
    }
    if (a.word == "for") {
      return exec_for(t);
    }
    if (a.word == "{") {
      return exec_brace(t);
    }
  }
  std::string buf = t;
  return sh_run_line(buf.data());
}

}  // namespace

bool sh_is_function(const std::string& name) {
  return g_funcs.find(name) != g_funcs.end();
}

void sh_list_functions(std::vector<std::string>& out) {
  for (const auto& kv : g_funcs) {
    out.push_back(kv.first);
  }
}

int sh_call_function(const std::vector<std::string>& args) {
  if (args.empty()) {
    return 127;
  }
  auto it = g_funcs.find(args[0]);
  if (it == g_funcs.end()) {
    return 127;
  }
  std::vector<std::string> pos(args.begin() + 1, args.end());
  sh_save_pos();
  sh_set_pos(pos);
  sh_scope_push();
  int st = sh_exec_text(it->second.body);
  if (sh_flow() == SH_FLOW_RETURN) {
    st = sh_flow_status();
    sh_clear_flow();
  }
  sh_scope_pop();
  sh_restore_pos();
  return st;
}

bool sh_needs_more(const std::string& raw) {
  if (trailing_continuation(raw)) {
    return true;
  }
  bool unclosed = false;
  std::string s = normalize(raw, &unclosed);
  if (unclosed) {
    return true;
  }
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == ';')) {
      i++;
    }
    if (i >= s.size()) {
      break;
    }
    StmtEnd end = statement_end(s, i);
    if (end.incomplete) {
      return true;
    }
    if (end.end <= i) {
      return false;
    }
    i = end.end;
  }
  return ends_with_connector(s);
}

int sh_exec_text(const std::string& raw) {
  bool unclosed = false;
  std::string s = normalize(raw, &unclosed);
  if (unclosed) {
    sh_err("sh: syntax error: unclosed quote\n");
    sh_set_status(1);
    return 1;
  }
  int st = sh_status();
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == ';')) {
      i++;
    }
    if (i >= s.size()) {
      break;
    }
    if (sh_flow() != SH_FLOW_NONE) {
      return st;
    }
    StmtEnd end = statement_end(s, i);
    if (end.incomplete) {
      sh_err("sh: syntax error: unexpected end of file\n");
      sh_set_status(1);
      return 1;
    }
    if (end.end < i) {
      break;
    }
    std::string stmt = s.substr(i, end.end - i);
    i = end.end;
    std::string body = stmt;
    if (end.background) {
      std::string trimmed = trim_copy(body);
      if (!trimmed.empty() && trimmed.back() == '&') {
        trimmed.pop_back();
        while (!trimmed.empty() &&
               (trimmed.back() == ' ' || trimmed.back() == '\t')) {
          trimmed.pop_back();
        }
      }
      if (is_control_start(trimmed)) {
        st = run_background(trimmed);
      } else {
        std::string buf = stmt;
        st = sh_run_line(buf.data());
      }
    } else {
      st = exec_one(body);
    }
    sh_set_status(st);
    if (sh_flow() != SH_FLOW_NONE) {
      return st;
    }
    if (sh_errexit() && !sh_in_cond() && !sh_is_interactive() && st != 0) {
      _exit(st & 0xff);
    }
  }
  return st;
}
