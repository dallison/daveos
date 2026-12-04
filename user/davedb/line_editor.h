// SPDX-License-Identifier: Apache-2.0
// Reads one command line with emacs-style editing, history recall,
// incremental history search and Tab completion.

#pragma once

#include "history.h"
#include "terminal.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

// What Tab can turn the word before the cursor into.
struct Completion {
  size_t start = 0;  // byte offset where that word begins
  std::vector<std::string> candidates;
};

using Completer =
    std::function<Completion(std::string_view line, size_t cursor)>;

enum class LineStatus {
  Ok,
  Eof,          // input closed, or Ctrl-D on an empty line
  Interrupted,  // Ctrl-C: the line was abandoned
};

struct LineResult {
  LineStatus status = LineStatus::Ok;
  std::string text;
};

// Every editing operation. kBindings in line_editor.cc maps keys to these.
enum class EditAction : uint8_t {
  None,
  Accept,
  Interrupt,
  EndOfFile,
  DeleteOrEof,
  BackwardChar,
  ForwardChar,
  BackwardWord,
  ForwardWord,
  LineStart,
  LineEnd,
  DeleteBackward,
  DeleteForward,
  KillToEnd,
  KillToStart,
  KillWordBackward,
  KillWordForward,
  KillSpaceWordBackward,
  Yank,
  Transpose,
  UpcaseWord,
  DowncaseWord,
  HistoryPrevious,
  HistoryNext,
  HistoryFirst,
  HistoryLast,
  SearchBackward,
  Complete,
  ClearScreen,
};

struct KeyBinding {
  Key key;
  char ch;  // for Key::Ctrl and Key::Meta
  EditAction action;
  std::string_view keys;  // as shown by "help editing"
  std::string_view what;
};

std::span<const KeyBinding> key_bindings();

class LineEditor {
 public:
  LineEditor(Terminal& term, History& history)
      : term_(term), history_(history) {}

  void set_completer(Completer completer) {
    completer_ = std::move(completer);
  }

  LineResult read_line(std::string_view prompt);

 private:
  enum class Outcome { Continue, Accept, Eof, Interrupt };

  Outcome apply(EditAction action);
  void insert(std::string_view text);
  void erase(size_t from, size_t to, bool kill);
  size_t previous_char(size_t pos) const;
  size_t next_char(size_t pos) const;
  size_t word_start(size_t pos) const;
  size_t word_end(size_t pos) const;
  void recase_word(bool upper);
  void show_history(size_t index);
  void complete();
  void list_candidates(const std::vector<std::string>& candidates,
                       size_t word_start);
  // Returns the key that ended the search and was not consumed.
  KeyPress reverse_search(bool* accepted);

  void redraw();
  void render(std::string_view prompt, std::string_view text,
              size_t cursor_bytes);
  void move_to_end();
  void bell();

  Terminal& term_;
  History& history_;
  Completer completer_;

  std::string prompt_;
  std::string buf_;
  size_t cursor_ = 0;      // byte offset, always on a character boundary
  size_t cursor_row_ = 0;  // screen rows between the prompt and the cursor
  size_t shown_cells_ = 0; // cells of prompt plus text last rendered
  std::string kill_;
  bool last_was_kill_ = false;
  bool last_was_complete_ = false;
  size_t history_index_ = 0;  // history_.size() while editing a new line
  std::string draft_;
};

}  // namespace davedb
