// SPDX-License-Identifier: Apache-2.0
// The user's terminal: key input for the line editor, and paged output for
// everything the debugger prints.

#pragma once

#include "result.h"

#include <termios.h>

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace davedb {

enum class Key : uint8_t {
  None,
  Char,  // |text| holds one UTF-8 character
  Ctrl,  // |ch| is the letter, lower case
  Meta,  // ESC then |ch|
  Enter,
  Tab,
  Backspace,
  MetaBackspace,
  Delete,
  Up,
  Down,
  Left,
  Right,
  Home,
  End,
  WordLeft,
  WordRight,
  PageUp,
  PageDown,
  Interrupt,  // Ctrl-C, as a byte or as SIGINT
  Eof,        // input closed
};

struct KeyPress {
  Key key = Key::None;
  char ch = 0;
  std::string text;
};

class Terminal {
 public:
  Terminal(int in_fd, int out_fd);
  Terminal(const Terminal&) = delete;
  Terminal& operator=(const Terminal&) = delete;
  ~Terminal();

  // True when a person is typing: both ends are terminals.
  bool interactive() const { return interactive_; }
  // Tests drive the editor through a pipe and say what size to pretend.
  void force_interactive(int columns, int rows);

  int columns() const;
  int rows() const;

  // Raw mode delivers each key as typed and turns Ctrl-C into a byte. The
  // inferior shares this terminal, so raw mode lasts only while a line is
  // being read.
  void enter_raw();
  void leave_raw();

  KeyPress read_key();
  // One line without editing, for scripts on standard input. False at EOF.
  bool read_plain_line(std::string* line);

  void write(std::string_view text);

 private:
  // -1: closed. -2: nothing arrived within |timeout_ms|.
  int read_byte(int timeout_ms);
  KeyPress read_escape();

  int in_;
  int out_;
  bool interactive_ = false;
  bool forced_ = false;
  int forced_columns_ = 80;
  int forced_rows_ = 24;
  bool raw_ = false;
  bool have_saved_ = false;
  termios saved_{};
};

// Everything the debugger prints goes through here, so long output pages
// and tests can capture it.
class Output {
 public:
  explicit Output(Terminal& term) : term_(term) {}

  void write(std::string_view text);

  template <class... Args>
  void print(std::format_string<Args...> fmt, Args&&... args) {
    write(std::format(fmt, std::forward<Args>(args)...));
  }

  template <class... Args>
  void println(std::format_string<Args...> fmt, Args&&... args) {
    std::string s = std::format(fmt, std::forward<Args>(args)...);
    s.push_back('\n');
    write(s);
  }

  // Called before each command: a new page starts and "q" at a --More--
  // prompt stops applying.
  void begin_command();
  // The user answered "q": the command's remaining output is dropped.
  bool cut() const { return cut_; }

  void set_paging(bool on) { paging_ = on; }
  // 0: follow the terminal.
  void set_height(int rows) { height_ = rows; }

  // While set, text is appended to |sink| instead of being shown.
  void capture(std::string* sink) { sink_ = sink; }

 private:
  void more_prompt();

  Terminal& term_;
  std::string* sink_ = nullptr;
  bool paging_ = true;
  bool cut_ = false;
  int height_ = 0;
  int lines_ = 0;
  int column_ = 0;
};

}  // namespace davedb
