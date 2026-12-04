// SPDX-License-Identifier: Apache-2.0
// The command processor. A command is one CommandSpec row: its names, where
// it appears in "help", what its argument completes to, and the function
// that runs it. Lookup, abbreviation, ambiguity reports, help, apropos and
// Tab completion are all derived from the table in commands.cc; nothing
// else has to change to add a command.

#pragma once

#include "debugger.h"
#include "history.h"
#include "line_editor.h"
#include "result.h"
#include "settings.h"
#include "terminal.h"

#include <cstdint>
#include <deque>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

class Interpreter;

struct CommandContext {
  Interpreter& shell;
  Debugger& dbg;
  Output& out;
  std::string_view args;  // what follows the command name, trimmed
  bool from_tty;          // typed by a person, so questions may be asked
};

using CommandHandler = Status (*)(CommandContext&);

enum class Category : uint8_t {
  Running,
  Breakpoints,
  Stack,
  Data,
  Files,
  Support,
};

// What the argument is, which decides how Tab completes it.
enum class ArgKind : uint8_t {
  None,
  Location,    // function, FILE:LINE
  Expression,  // variables, functions, $registers
  File,
  Signal,
  Setting,
  Command,
  BreakpointId,
};

enum CommandFlags : uint8_t {
  kRepeat = 1,        // an empty line runs it again, arguments and all
  kRepeatBare = 2,    // ... again without its arguments ("list", "x")
  kNeedsProcess = 4,  // refused unless a process is being debugged
  kNeedsProgram = 8,  // refused unless a program file is loaded
};

struct CommandSpec {
  std::string_view name;
  std::string_view aliases;  // space separated; each is an exact match
  Category category;
  std::string_view usage;
  std::string_view summary;  // one line, for the command list
  std::string_view help;     // the rest of "help NAME"
  CommandHandler handler = nullptr;
  ArgKind completes = ArgKind::None;
  uint8_t flags = 0;
  std::span<const CommandSpec> subcommands = {};
};

// The top-level table, defined in commands.cc.
std::span<const CommandSpec> command_table();
std::string_view category_title(Category category);

// |word| as an exact name, an exact alias, or a prefix of exactly one
// name. |what| names the table in errors: "command", "info subcommand".
Result<const CommandSpec*> find_command(std::span<const CommandSpec> table,
                                        std::string_view word,
                                        std::string_view what);

// Splits "  word  rest " into "word" and "rest".
std::string_view first_word(std::string_view text, std::string_view* rest);
std::string_view trim(std::string_view text);

class Interpreter {
 public:
  Interpreter(Debugger& dbg, Output& out, Terminal& term, Settings& settings);

  // Reads and runs commands until "quit" or end of input. Returns the
  // process exit status.
  int run();
  // With |batch| the loop ends when the queued commands run out.
  void set_batch(bool batch) { batch_ = batch; }

  // Runs one line. An error is returned, not printed.
  Status execute(std::string_view line, bool from_tty);
  // Queues commands to run before any more input is read. |separators|
  // are the characters that end a command in |script|.
  void queue(std::string_view script, std::string_view separators = "\n");
  Status source(const std::string& path);

  void quit(int status);
  // False only when a person answers no. Scripts are never asked.
  bool confirm(std::string_view question, bool from_tty);
  // Lines up to "end", for "commands" and "define".
  Result<std::vector<std::string>> read_block();

  History& history() { return history_; }
  std::map<std::string, std::string, std::less<>>& aliases() {
    return aliases_;
  }
  std::map<std::string, std::vector<std::string>, std::less<>>& macros() {
    return macros_;
  }

  Completion complete(std::string_view line, size_t cursor);

  void load_history();
  void save_history();
  // Applies the settings other parts keep a copy of.
  void apply_settings();

 private:
  bool next_line(std::string_view prompt, std::string* line, bool* from_tty);
  std::string history_path() const;

  Debugger& dbg_;
  Output& out_;
  Terminal& term_;
  Settings& settings_;
  History history_;
  LineEditor editor_;
  std::deque<std::string> pending_;
  std::map<std::string, std::string, std::less<>> aliases_;
  std::map<std::string, std::vector<std::string>, std::less<>> macros_;
  std::string repeat_;
  bool batch_ = false;
  bool done_ = false;
  int status_ = 0;
  int errors_ = 0;
};

}  // namespace davedb
