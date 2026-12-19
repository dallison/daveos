#pragma once

/*
 * Class-based /bin/sh for DaveOS.
 *
 * Shell is the process-wide owner of variables, jobs, history, and the
 * interactive line editor. sh.cc / sh_edit.cc / sh_script.cc use
 * Shell::get(); free sh_* wrappers remain for call sites that still want
 * the old procedural API.
 */

#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/types.h>

namespace daveos::sh {

enum class Flow {
  None = 0,
  Break = 1,
  Continue = 2,
  Return = 3,
};

struct Var {
  std::string value;
  bool exported = false;
};

struct Job {
  int id = 0;
  std::vector<pid_t> pids;
  pid_t pgid = 0;
  std::string cmd;
  bool running = true;
  bool stopped = false;
  int status = 0;
};

struct SavedVar {
  std::string name;
  bool existed = false;
  Var var;
};

/* Programmable completion spec, as registered by the `complete` builtin. */
struct CompSpec {
  enum class Kind { Command = 0, Function = 1, Words = 2 };
  Kind kind = Kind::Command;
  std::string value;
};

class History {
 public:
  static constexpr int kMax = 200;

  void add(const std::string& line);
  void clear();
  void show() const;
  /*
   * csh history substitution. 0: in was unchanged. 1: out is the line to run.
   * 2: out is print-only (:p). -1: err is set and the line must not run.
   */
  [[nodiscard]] int expand(const std::string& in, std::string& out,
                           std::string& err) const;
  [[nodiscard]] const std::vector<std::string>& lines() const { return lines_; }
  [[nodiscard]] std::vector<std::string>& lines() { return lines_; }

 private:
  enum class Bang { Literal, Ok, Error };

  [[nodiscard]] const std::string* by_number(int n) const;
  [[nodiscard]] int last_number() const;
  [[nodiscard]] Bang designator(const std::string& in, size_t& i,
                                const std::string& so_far, std::string& repl,
                                bool& print_only, std::string& err) const;
  [[nodiscard]] bool polish(const std::string& in, size_t& i, bool string_event,
                            std::string& text, bool& print_only,
                            std::string& err) const;

  std::vector<std::string> lines_;
  int first_ = 1;
  mutable std::string sub_from_;
  mutable std::string sub_to_;
  mutable int match_word_ = -1;
};

class Shell {
 public:
  Shell() = default;
  Shell(const Shell&) = delete;
  Shell& operator=(const Shell&) = delete;

  /* Process-wide singleton (static storage — not stack; matches former
   * file-scope globals and keeps the object off the EL0 stack). */
  [[nodiscard]] static Shell& get();

  /* Interactive entry (argc/argv). Named run() so it is not confused with
   * hosted main(). */
  [[nodiscard]] int run(int argc, char** argv);

  void outs(const char* s);
  void outc(char c);
  void err(const char* s);
  void err(const std::string& s);

  void init_vars();
  void rebuild_environ();

  [[nodiscard]] std::string get_var(const std::string& name) const;
  int set_var(const std::string& name, const std::string& value, bool exp);
  void unset_var(const std::string& name);

  void save_pos();
  void restore_pos();
  void set_pos(const std::vector<std::string>& args);
  [[nodiscard]] std::vector<std::string> positional() const { return pos; }

  void scope_push();
  void scope_pop();

  [[nodiscard]] bool interactive() const { return interactive_; }
  void set_interactive(bool on) { interactive_ = on; }
  [[nodiscard]] int status() const { return status_; }
  void set_status(int s) { status_ = s; }
  [[nodiscard]] Flow flow() const { return flow_; }
  [[nodiscard]] int flow_status() const { return flow_status_; }
  void set_flow(Flow f, int st);
  void clear_flow() { flow_ = Flow::None; }
  [[nodiscard]] bool consume_loop_flow();

  [[nodiscard]] bool in_cond() const { return in_cond_; }
  void set_cond(bool on) { in_cond_ = on; }
  [[nodiscard]] bool errexit() const { return errexit_; }
  void set_errexit(bool on) { errexit_ = on; }
  [[nodiscard]] bool noglob() const { return noglob_; }
  void set_noglob(bool on) { noglob_ = on; }
  [[nodiscard]] bool xtrace() const { return xtrace_; }
  void set_xtrace(bool on) { xtrace_ = on; }
  [[nodiscard]] bool plain() const { return plain_; }
  void set_plain(bool on) { plain_ = on; }
  [[nodiscard]] bool keep_redirs() const { return keep_redirs_; }
  void set_keep_redirs(bool on) { keep_redirs_ = on; }

  [[nodiscard]] int func_depth() const { return func_depth_; }
  void enter_func() { ++func_depth_; }
  void leave_func() {
    if (func_depth_ > 0) {
      --func_depth_;
    }
  }
  [[nodiscard]] int source_depth() const { return source_depth_; }
  void enter_source() { ++source_depth_; }
  void leave_source() {
    if (source_depth_ > 0) {
      --source_depth_;
    }
  }

  [[nodiscard]] const char* arg0() const { return arg0_; }
  void set_arg0(const char* a) { arg0_ = (a != nullptr) ? a : "sh"; }

  [[nodiscard]] int break_n() const { return break_n_; }
  void set_break_n(int n) { break_n_ = n; }

  [[nodiscard]] History& history() { return history_; }
  [[nodiscard]] const History& history() const { return history_; }

  /* 0 = line ready, 1 = cancelled, -1 = EOF. */
  [[nodiscard]] int edit_line(std::string& line, bool secondary);

  [[nodiscard]] int run_line(char* line);
  [[nodiscard]] int exec_text(const std::string& text);
  [[nodiscard]] bool needs_more(const std::string& text) const;
  void expand_words(const std::string& text, std::vector<std::string>& out);
  [[nodiscard]] std::string capture(const std::string& cmd);
  [[nodiscard]] long arith(const std::string& expr, bool* ok);

  [[nodiscard]] bool is_builtin(const std::string& name) const;
  void list_builtins(std::vector<std::string>& out) const;
  void list_aliases(std::vector<std::string>& out) const;
  [[nodiscard]] bool lookup_alias(const std::string& name,
                                  std::string* value) const;

  [[nodiscard]] bool is_function(const std::string& name) const;
  void list_functions(std::vector<std::string>& out) const;
  [[nodiscard]] int call_function(const std::vector<std::string>& args);

  [[nodiscard]] std::string find_on_path(const std::string& name) const;

  /* Mutable shell tables (used heavily by the executor). */
  std::unordered_map<std::string, Var> vars;
  std::vector<std::string> env_storage;
  std::vector<char*> envp;
  std::vector<Job> jobs;
  int next_job_id = 1;
  int current_job = 0;
  std::vector<std::string> pos;
  std::vector<std::vector<std::string>> pos_stack;
  std::vector<std::string> dirstack;
  std::unordered_map<std::string, std::string> aliases;
  std::unordered_map<std::string, CompSpec> compspecs;
  std::vector<std::vector<SavedVar>> scopes;

 private:
  [[nodiscard]] int run_script(const char* cmd);
  [[nodiscard]] int run_file(const char* path);

  History history_;

  int status_ = 0;
  const char* arg0_ = "sh";
  bool interactive_ = false;
  bool noglob_ = false;
  bool errexit_ = false;
  bool xtrace_ = false;
  bool plain_ = false;
  bool in_cond_ = false;
  bool keep_redirs_ = false;
  Flow flow_ = Flow::None;
  int flow_status_ = 0;
  int break_n_ = 1;
  int func_depth_ = 0;
  int source_depth_ = 0;
};

}  // namespace daveos::sh

/* Match former SH_FLOW_* values (also daveos::sh::Flow). */
inline constexpr int SH_FLOW_NONE =
    static_cast<int>(daveos::sh::Flow::None);
inline constexpr int SH_FLOW_BREAK =
    static_cast<int>(daveos::sh::Flow::Break);
inline constexpr int SH_FLOW_CONTINUE =
    static_cast<int>(daveos::sh::Flow::Continue);
inline constexpr int SH_FLOW_RETURN =
    static_cast<int>(daveos::sh::Flow::Return);

/* Procedural façade (same names as the former sh_priv.h). */
void sh_outs(const char* s);
void sh_outc(char c);
void sh_err(const char* s);
void sh_err(const std::string& s);

bool sh_is_interactive();
void sh_set_interactive(bool on);
int sh_status();
void sh_set_status(int status);
int sh_flow();
int sh_flow_status();
void sh_set_flow(int flow, int status);
void sh_clear_flow();
bool sh_consume_loop_flow();

bool sh_in_cond();
void sh_set_cond(bool on);
bool sh_errexit();

std::string sh_get_var(const std::string& name);
int sh_set_var(const std::string& name, const std::string& value, bool exp);
void sh_unset_var(const std::string& name);

void sh_save_pos();
void sh_restore_pos();
void sh_set_pos(const std::vector<std::string>& args);
std::vector<std::string> sh_positional();

void sh_scope_push();
void sh_scope_pop();
int sh_func_depth();
int sh_source_depth();
void sh_source_enter();
void sh_source_leave();

int sh_run_line(char* line);
void sh_expand_words(const std::string& text, std::vector<std::string>& out);
std::string sh_capture(const std::string& cmd);
long sh_arith(const std::string& expr, bool* ok);

bool sh_is_builtin(const std::string& name);
void sh_list_builtins(std::vector<std::string>& out);
void sh_list_aliases(std::vector<std::string>& out);
bool sh_lookup_alias(const std::string& name, std::string* value);

bool sh_is_function(const std::string& name);
void sh_list_functions(std::vector<std::string>& out);
int sh_call_function(const std::vector<std::string>& args);

int sh_exec_text(const std::string& text);
bool sh_needs_more(const std::string& text);

void sh_history_add(const std::string& line);
void sh_history_show();
void sh_history_clear();
int sh_history_expand(const std::string& in, std::string& out, std::string& err);

int sh_edit_line(std::string& line, bool secondary);

void sh_job_add(int pid, const std::string& cmd);
std::string sh_find_on_path(const std::string& name);

/* True if a `complete` spec exists for |cmd| (or its basename). Fills |out|
 * with candidate words. |line| / |point| / |cword| match bash COMP_*. */
bool sh_programmable_complete(const std::string& cmd, const std::string& cur,
                              const std::string& prev, const std::string& line,
                              size_t point, int cword,
                              std::vector<std::string>& out);
