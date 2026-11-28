#pragma once

#include <string>
#include <string_view>
#include <vector>

/* Cross-file API for /bin/sh. The execution engine lives in sh.cc; the line
 * editor in sh_edit.cc; compound commands and functions in sh_script.cc. */

enum ShFlow {
  SH_FLOW_NONE = 0,
  SH_FLOW_BREAK = 1,
  SH_FLOW_CONTINUE = 2,
  SH_FLOW_RETURN = 3
};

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
/* break/continue N. Returns true when this loop level consumes the flow. */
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
bool sh_history_expand(const std::string& in, std::string& out);

/* 0 = line ready, 1 = cancelled (Ctrl-C), -1 = EOF. */
int sh_edit_line(std::string& line, bool secondary);

void sh_job_add(int pid, const std::string& cmd);
std::string sh_find_on_path(const std::string& name);
