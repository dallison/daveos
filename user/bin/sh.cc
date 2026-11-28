/*
 * /bin/sh — early Bourne-like shell for DaveOS (C++).
 *
 * Features (starter set):
 *   - Interactive prompt and `sh -c 'cmd'`
 *   - Words, single/double quotes
 *   - $VAR / ${VAR} expansion; $? $$ $0
 *   - NAME=value assignments and `export` / `unset`
 *   - Pipelines: cmd | cmd | …
 *   - Lists: cmd && cmd || cmd
 *   - Background: cmd &   jobs / fg / bg / wait
 *   - Redirection: < > >> and N> N>> (e.g. 2>/dev/null)
 *   - Builtins: cd pwd echo export unset exit help true false id
 *               jobs fg bg wait
 *   - External commands via fork + execvp (PATH)
 *
 * Not yet: tty process groups (setpgid/tcsetpgrp), $(…), arithmetic,
 * if/while/for, globs, 2>&1.
 */
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr size_t kLineMax = 512;
constexpr size_t kPipeMax = 8;
constexpr size_t kArgMax = 64;
constexpr size_t kNameMax = 64;
constexpr size_t kValMax = 256;

enum TokKind {
  TOK_WORD = 1,
  TOK_PIPE,
  TOK_ANDAND, /* && */
  TOK_OROR,   /* || */
  TOK_AMP,    /* & */
  TOK_LT,
  TOK_GT,
  TOK_GTGT,
  TOK_SEMI,
  TOK_END
};

struct Tok {
  int kind = TOK_END;
  std::string text;
};

struct Redir {
  int kind = 0; /* TOK_LT / TOK_GT / TOK_GTGT */
  int fd = -1;  /* -1 → default (0 for <, 1 for >); else N in N>file */
  std::string path;
};

struct Cmd {
  std::vector<std::string> args;
  Redir in;
  Redir out;
  Redir err; /* fd 2 (2> / 2>>) */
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

struct Var {
  std::string value;
  bool exported = false;
};

struct Job {
  int id = 0;
  std::vector<pid_t> pids;
  std::string cmd;
  bool running = true;
  int status = 0; /* status of last process in the pipeline */
};

std::unordered_map<std::string, Var> g_vars;
std::vector<std::string> g_env_storage;
std::vector<char*> g_envp;
int g_status = 0;
const char* g_arg0 = "sh";
bool g_interactive = false;
std::vector<Job> g_jobs;
int g_next_job_id = 1;
int g_current_job = 0; /* %+ — most recently (bg) started or stopped */

/* Interactive echo must bypass stdio buffering (stdout is line-buffered). */
void outs(const char* s) {
  if (s == nullptr || *s == '\0') {
    return;
  }
  (void)write(1, s, std::strlen(s));
}

void outc(char c) { (void)write(1, &c, 1); }

void out_err(const char* s) {
  if (s == nullptr) {
    return;
  }
  (void)write(2, s, std::strlen(s));
}

void out_err(const std::string& s) {
  if (!s.empty()) {
    (void)write(2, s.data(), s.size());
  }
}

template <class... Args>
void errf(std::format_string<Args...> fmt, Args&&... args) {
  out_err(std::format(fmt, static_cast<Args&&>(args)...));
}

bool is_name_start(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool is_name_char(char c) {
  return is_name_start(c) || (c >= '0' && c <= '9');
}

void rebuild_environ() {
  g_env_storage.clear();
  g_envp.clear();
  for (const auto& kv : g_vars) {
    if (!kv.second.exported) {
      continue;
    }
    g_env_storage.push_back(std::format("{}={}", kv.first, kv.second.value));
  }
  g_envp.reserve(g_env_storage.size() + 1);
  for (std::string& s : g_env_storage) {
    g_envp.push_back(s.data());
  }
  g_envp.push_back(nullptr);
  environ = g_envp.data();
}

int set_var(const std::string& name, const std::string& value, bool export_it) {
  if (name.empty() || name.size() >= kNameMax || value.size() >= kValMax) {
    return -1;
  }
  Var& v = g_vars[name];
  v.value = value;
  if (export_it) {
    v.exported = true;
  }
  rebuild_environ();
  return 0;
}

void unset_var(const std::string& name) {
  if (g_vars.erase(name) != 0) {
    rebuild_environ();
  }
}

std::string get_var(const std::string& name) {
  if (name == "?") {
    return std::format("{}", g_status < 0 ? 0 : g_status);
  }
  if (name == "$") {
    return std::format("{}", static_cast<unsigned>(getpid()));
  }
  if (name == "0") {
    return g_arg0;
  }
  auto it = g_vars.find(name);
  return it != g_vars.end() ? it->second.value : "";
}

std::string expand_word(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size();) {
    if (in[i] != '$') {
      out.push_back(in[i++]);
      continue;
    }
    i++;
    std::string name;
    if (i < in.size() && in[i] == '{') {
      i++;
      while (i < in.size() && in[i] != '}') {
        name.push_back(in[i++]);
      }
      if (i < in.size() && in[i] == '}') {
        i++;
      }
    } else if (i < in.size() &&
               (in[i] == '?' || in[i] == '$' ||
                (in[i] >= '0' && in[i] <= '9' &&
                 (i + 1 >= in.size() || !is_name_char(in[i + 1]))))) {
      name.push_back(in[i++]);
    } else if (i < in.size() && is_name_start(in[i])) {
      while (i < in.size() && is_name_char(in[i])) {
        name.push_back(in[i++]);
      }
    } else {
      out.push_back('$');
      continue;
    }
    out += get_var(name);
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
      (void)write(1, "\n", 1);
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
    (void)write(1, &c, 1);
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
        continue;
      }
      toks.push_back({TOK_AMP, {}});
      p++;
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
      } else {
        toks.push_back({TOK_GT, {}});
        p += 1;
      }
      continue;
    }

    std::string word;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '|' && *p != ';' &&
           *p != '<' && *p != '>' && *p != '&') {
      if (*p == '\'') {
        p++;
        while (*p != '\0' && *p != '\'') {
          word.push_back(*p++);
        }
        if (*p == '\'') {
          p++;
        }
        continue;
      }
      if (*p == '"') {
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
        word += expand_word(piece);
        continue;
      }
      if (*p == '\\' && p[1] != '\0') {
        p++;
        word.push_back(*p++);
        continue;
      }
      if (*p == '$') {
        std::string piece;
        piece.push_back(*p++);
        if (*p == '{') {
          piece.push_back(*p++);
          while (*p != '\0' && *p != '}') {
            piece.push_back(*p++);
          }
          if (*p == '}') {
            piece.push_back(*p++);
          }
        } else if (*p == '?' || *p == '$' ||
                   (*p >= '0' && *p <= '9' && !is_name_char(p[1]))) {
          piece.push_back(*p++);
        } else if (is_name_start(*p)) {
          while (is_name_char(*p)) {
            piece.push_back(*p++);
          }
        }
        word += expand_word(piece);
        continue;
      }
      word.push_back(*p++);
    }
    toks.push_back({TOK_WORD, std::move(word)});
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
  Redir* slot = nullptr;
  if (rk == TOK_LT) {
    if (fd < 0) {
      fd = 0;
    }
    if (fd != 0) {
      out_err("sh: only 0< supported for input\n");
      return -1;
    }
    slot = &cmd->in;
  } else {
    if (fd < 0) {
      fd = 1;
    }
    if (fd == 1) {
      slot = &cmd->out;
    } else if (fd == 2) {
      slot = &cmd->err;
    } else {
      out_err("sh: only 1>/2> supported for output\n");
      return -1;
    }
  }
  slot->kind = rk;
  slot->fd = fd;
  slot->path = path;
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
             toks[i + 1].kind == TOK_GTGT)) {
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
          toks[i].kind == TOK_GTGT) {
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

int apply_one_redir(const Redir& r, int default_fd) {
  if (r.kind == 0 || r.path.empty()) {
    return 0;
  }
  int target = r.fd >= 0 ? r.fd : default_fd;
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
  int flags = O_WRONLY | O_CREAT;
  if (r.kind == TOK_GTGT) {
    flags |= O_APPEND;
  } else {
    flags |= O_TRUNC;
  }
  int fd = open(r.path.c_str(), flags, 0644);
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

int apply_redirs(Cmd& cmd) {
  if (apply_one_redir(cmd.in, 0) != 0) {
    return -1;
  }
  if (apply_one_redir(cmd.out, 1) != 0) {
    return -1;
  }
  if (apply_one_redir(cmd.err, 2) != 0) {
    return -1;
  }
  return 0;
}

/* DaveOS waitpid stores the raw exit code (or 128+sig), not wait(2) encoding. */
bool cmd_succeeded(int status) { return status == 0; }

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
    if (c.in.kind) {
      add("<");
      add(c.in.path);
    }
    if (c.out.kind) {
      add(c.out.kind == TOK_GTGT ? ">>" : ">");
      add(c.out.path);
    }
    if (c.err.kind) {
      add(c.err.kind == TOK_GTGT ? "2>>" : "2>");
      add(c.err.path);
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
  for (Job& j : g_jobs) {
    if (j.id == id) {
      return &j;
    }
  }
  return nullptr;
}

Job* find_job_by_pid(pid_t pid) {
  for (Job& j : g_jobs) {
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
      if (g_current_job == 0) {
        if (err) {
          *err = "sh: no current job\n";
        }
        return 0;
      }
      return g_current_job;
    }
    if (rest == "-") {
      int prev = 0;
      for (const Job& j : g_jobs) {
        if (j.id != g_current_job) {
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

int register_job(std::vector<pid_t> pids, std::string cmd) {
  if (pids.empty()) {
    return 0;
  }
  Job j;
  j.id = g_next_job_id++;
  j.pids = std::move(pids);
  j.cmd = std::move(cmd);
  j.running = true;
  g_current_job = j.id;
  int id = j.id;
  pid_t last = j.pids.back();
  g_jobs.push_back(std::move(j));
  if (g_interactive) {
    errf("[{}] {}\n", id, last);
  }
  return id;
}

void remove_job(int id) {
  for (auto it = g_jobs.begin(); it != g_jobs.end(); ++it) {
    if (it->id == id) {
      bool was_current = (g_current_job == id);
      g_jobs.erase(it);
      if (was_current) {
        g_current_job = g_jobs.empty() ? 0 : g_jobs.back().id;
      }
      return;
    }
  }
}

void note_job_done(Job& j, bool notify) {
  j.running = false;
  if (notify && g_interactive) {
    const char* mark = (j.id == g_current_job) ? "+" : "-";
    errf("[{}]{} Done                    {}\n", j.id, mark, j.cmd);
  }
}

/* Reap finished children that belong to tracked jobs. */
void reap_jobs(bool notify) {
  bool progress = true;
  while (progress) {
    progress = false;
    for (Job& j : g_jobs) {
      if (!j.running) {
        continue;
      }
      for (size_t i = 0; i < j.pids.size(); i++) {
        if (j.pids[i] <= 0) {
          continue;
        }
        int st = 0;
        pid_t got = waitpid(j.pids[i], &st, WNOHANG);
        if (got == 0) {
          continue;
        }
        if (got == j.pids[i]) {
          j.pids[i] = -got; /* mark reaped */
          j.status = st;
          progress = true;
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
  /* Drop finished jobs after notification. */
  for (auto it = g_jobs.begin(); it != g_jobs.end();) {
    if (!it->running) {
      if (g_current_job == it->id) {
        g_current_job = 0;
      }
      it = g_jobs.erase(it);
    } else {
      ++it;
    }
  }
  if (g_current_job == 0) {
    for (const Job& j : g_jobs) {
      g_current_job = j.id;
    }
  }
}

int wait_job_pids(Job& j) {
  int status = j.status;
  for (size_t i = 0; i < j.pids.size(); i++) {
    if (j.pids[i] <= 0) {
      continue;
    }
    int st = 0;
    if (waitpid(j.pids[i], &st, 0) == j.pids[i]) {
      status = st;
    }
    j.pids[i] = -j.pids[i];
  }
  j.status = status;
  j.running = false;
  return status;
}

using BuiltinFn = int (*)(Cmd&);

struct Builtin {
  std::string_view name;
  BuiltinFn fn;
};

int bi_exit(Cmd& cmd) {
  int code = g_status;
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

int bi_cd(Cmd& cmd) {
  std::string path = cmd.args.size() > 1 ? cmd.args[1] : get_var("HOME");
  if (path.empty()) {
    path = "/";
  }
  if (chdir(path.c_str()) != 0) {
    out_err("cd: failed\n");
    return 1;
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

int bi_echo(Cmd& cmd) {
  std::string line;
  for (size_t i = 1; i < cmd.args.size(); i++) {
    if (i > 1) {
      line.push_back(' ');
    }
    line += cmd.args[i];
  }
  std::println("{}", line);
  return 0;
}

int bi_export(Cmd& cmd) {
  if (cmd.args.size() == 1) {
    for (const auto& kv : g_vars) {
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
      auto it = g_vars.find(cmd.args[i]);
      if (it != g_vars.end()) {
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

void print_id_name(unsigned id, bool user) {
  std::print("{}", id);
  if (user) {
    if (struct passwd* pw = getpwuid(static_cast<uid_t>(id));
        pw != nullptr && pw->pw_name != nullptr) {
      std::print("({})", pw->pw_name);
    }
  } else if (struct group* gr = getgrgid(static_cast<gid_t>(id));
             gr != nullptr && gr->gr_name != nullptr) {
    std::print("({})", gr->gr_name);
  }
}

void print_ugid(const char* label, unsigned id, bool user) {
  std::print("{}=", label);
  print_id_name(id, user);
}

int bi_id(Cmd&) {
  uid_t ruid = getuid();
  uid_t euid = geteuid();
  gid_t rgid = getgid();
  gid_t egid = getegid();
  print_ugid("uid", ruid, true);
  if (euid != ruid) {
    std::print(" ");
    print_ugid("euid", euid, true);
  }
  std::print(" ");
  print_ugid("gid", rgid, false);
  if (egid != rgid) {
    std::print(" ");
    print_ugid("egid", egid, false);
  }

  gid_t groups[32];
  int ng = getgroups(static_cast<int>(std::size(groups)), groups);
  std::print(" groups=");
  print_id_name(egid, false);
  if (ng > 0) {
    for (int i = 0; i < ng; i++) {
      if (groups[static_cast<size_t>(i)] == egid) {
        continue;
      }
      std::print(",");
      print_id_name(groups[static_cast<size_t>(i)], false);
    }
  }
  std::println("");
  return 0;
}

int bi_help(Cmd&);
int bi_jobs(Cmd&);
int bi_fg(Cmd&);
int bi_bg(Cmd&);
int bi_wait(Cmd&);

constexpr Builtin k_builtins[] = {
    {"cd", bi_cd},         {"pwd", bi_pwd},     {"echo", bi_echo},
    {"export", bi_export}, {"unset", bi_unset}, {"exit", bi_exit},
    {"help", bi_help},     {"true", bi_true},   {":", bi_true},
    {"false", bi_false},   {"id", bi_id},       {"jobs", bi_jobs},
    {"fg", bi_fg},         {"bg", bi_bg},       {"wait", bi_wait},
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
  outs("    pipelines |  lists && ||  background &\n");
  outs("    redirs < > >> N> N>>  jobs/fg/bg/wait  %%, %n\n");
  outs("    vars $NAME ${NAME} NAME=val  PATH default /bin\n");
  return 0;
}

int bi_jobs(Cmd&) {
  reap_jobs(false);
  for (const Job& j : g_jobs) {
    const char* mark = (j.id == g_current_job) ? "+" : "-";
    errf("[{}]{} Running                 {}\n", j.id, mark, j.cmd);
  }
  return 0;
}

int bi_fg(Cmd& cmd) {
  reap_jobs(false);
  std::string err;
  int spec = 0;
  if (cmd.args.size() >= 2) {
    spec = parse_job_spec(cmd.args[1], &err);
  } else if (g_current_job != 0) {
    spec = g_current_job;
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
  g_current_job = j->id;
  if (g_interactive) {
    errf("{}\n", j->cmd);
  }
  /* Continue in case the job was stopped via kill -STOP. */
  for (pid_t p : j->pids) {
    if (p > 0) {
      (void)kill(p, SIGCONT);
    }
  }
  int status = wait_job_pids(*j);
  remove_job(j->id);
  return status;
}

int bi_bg(Cmd& cmd) {
  reap_jobs(false);
  std::string err;
  int spec = 0;
  if (cmd.args.size() >= 2) {
    spec = parse_job_spec(cmd.args[1], &err);
  } else if (g_current_job != 0) {
    spec = g_current_job;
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
  g_current_job = j->id;
  for (pid_t p : j->pids) {
    if (p > 0) {
      (void)kill(p, SIGCONT);
    }
  }
  if (g_interactive) {
    errf("[{}]+ {} &\n", j->id, j->cmd);
  }
  return 0;
}

int bi_wait(Cmd& cmd) {
  reap_jobs(false);
  if (cmd.args.size() < 2) {
    int status = 0;
    while (!g_jobs.empty()) {
      Job& j = g_jobs.front();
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
  return st;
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
  errf("sh: {}: not found\n", argv[0]);
  _exit(127);
}

int run_pipeline_foreground_builtin(Cmd& cmd) {
  int saved0 = -1, saved1 = -1, saved2 = -1;
  apply_assigns(cmd, false);
  bool need_redir = cmd.in.kind || cmd.out.kind || cmd.err.kind;
  if (need_redir) {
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
  int rc = run_builtin(cmd);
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
  return rc;
}

int run_pipeline(Pipeline& pl, bool background) {
  if (pl.cmds.size() == 1 && pl.cmds[0].args.empty()) {
    if (background) {
      return 0;
    }
    apply_assigns(pl.cmds[0], false);
    return 0;
  }

  if (!background && pl.cmds.size() == 1 && !pl.cmds[0].args.empty() &&
      is_builtin(pl.cmds[0].args[0])) {
    return run_pipeline_foreground_builtin(pl.cmds[0]);
  }

  int n = (int)pl.cmds.size();
  int pipes[kPipeMax][2];
  pid_t pids[kPipeMax];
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
      if (is_builtin(pl.cmds[i].args[0])) {
        apply_assigns(pl.cmds[i], false);
        if (apply_redirs(pl.cmds[i]) != 0) {
          _exit(1);
        }
        _exit(run_builtin(pl.cmds[i]) & 0xff);
      }
      run_external_child(pl.cmds[i]);
    }
    pids[i] = pid;
  }

  for (int j = 0; j < n - 1; j++) {
    close(pipes[j][0]);
    close(pipes[j][1]);
  }

  if (background) {
    std::vector<pid_t> v(pids, pids + n);
    (void)register_job(std::move(v), pipeline_cmd_str(pl));
    return 0;
  }

  int status = 0;
  for (int i = 0; i < n; i++) {
    int st = 0;
    if (waitpid(pids[i], &st, 0) != pids[i]) {
      status = 1;
    } else {
      status = st;
    }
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
    g_status = status;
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
  int last = g_status;
  for (int s = 0; s < nseg; s++) {
    std::vector<Tok> toks;
    int ntok = tokenize(segs[s], toks);
    if (ntok < 0) {
      last = 1;
      g_status = last;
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
    g_status = last;
  }
  return last;
}

void init_vars() {
  g_vars.clear();
  const char* path = getenv("PATH");
  const char* home = getenv("HOME");
  const char* user = getenv("USER");
  (void)set_var("PATH", path != nullptr && path[0] != '\0' ? path : "/bin",
                true);
  (void)set_var("HOME", home != nullptr && home[0] != '\0' ? home : "/", true);
  if (user != nullptr && user[0] != '\0') {
    (void)set_var("USER", user, true);
  }
  const char* logname = getenv("LOGNAME");
  if (logname != nullptr && logname[0] != '\0') {
    (void)set_var("LOGNAME", logname, true);
  }
  (void)set_var("PWD", "/", false);
}

int run_script(const char* cmd) {
  char buf[kLineMax];
  size_t n = std::strlen(cmd);
  if (n + 1 > sizeof(buf)) {
    out_err("sh: -c command too long\n");
    return 1;
  }
  std::memcpy(buf, cmd, n + 1);
  return run_line(buf) & 0xff;
}

/* Skip leading blanks; treat blank / #-comment lines as no-ops. */
const char* script_line_body(char* line) {
  char* p = line;
  while (*p == ' ' || *p == '\t') {
    p++;
  }
  if (*p == '\0' || *p == '#') {
    return nullptr;
  }
  return p;
}

int run_file(const char* path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    errf("sh: {}: cannot open\n", path);
    return 1;
  }
  char line[kLineMax];
  size_t len = 0;
  for (;;) {
    char c = 0;
    ssize_t n = read(fd, &c, 1);
    if (n < 0) {
      close(fd);
      return 1;
    }
    if (n == 0) {
      if (len > 0) {
        line[len] = '\0';
        if (const char* body = script_line_body(line); body != nullptr) {
          char tmp[kLineMax];
          std::snprintf(tmp, sizeof(tmp), "%s", body);
          (void)run_line(tmp);
        }
      }
      break;
    }
    if (c == '\n') {
      line[len] = '\0';
      if (const char* body = script_line_body(line); body != nullptr) {
        char tmp[kLineMax];
        std::snprintf(tmp, sizeof(tmp), "%s", body);
        (void)run_line(tmp);
      }
      len = 0;
      continue;
    }
    if (len + 1 < sizeof(line)) {
      line[len++] = c;
    }
  }
  close(fd);
  return g_status & 0xff;
}

}  // namespace

int main(int argc, char** argv) {
  g_arg0 = (argc > 0 && argv[0] != nullptr) ? argv[0] : "sh";
  init_vars();

  if (argc >= 3 && std::strcmp(argv[1], "-c") == 0) {
    return run_script(argv[2]);
  }
  if (argc >= 2 && argv[1] != nullptr && argv[1][0] != '-') {
    return run_file(argv[1]);
  }

  g_interactive = true;
  std::println("DaveOS sh — type help");
  for (;;) {
    char cwd[128];
    char line[kLineMax];
    reap_jobs(true);
    if (getcwd(cwd, sizeof(cwd)) != nullptr) {
      (void)set_var("PWD", cwd, false);
      std::print("{}$ ", cwd);
    } else {
      outs("$ ");
    }
    if (read_line(line, sizeof(line)) < 0) {
      outs("\n");
      break;
    }
    (void)run_line(line);
  }
  return g_status & 0xff;
}
