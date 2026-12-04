// SPDX-License-Identifier: Apache-2.0

#include "line_editor.h"

#include <algorithm>

namespace davedb {

namespace {

using enum EditAction;

// The key map. Adding a key is one row here; a new operation is one
// EditAction and one case in LineEditor::apply.
constexpr KeyBinding kBindings[] = {
    {Key::Enter, 0, Accept, "Enter", "run the line"},
    {Key::Interrupt, 0, Interrupt, "C-c", "abandon the line"},
    {Key::Ctrl, 'g', Interrupt, "C-g", "abandon the line"},
    {Key::Eof, 0, EndOfFile, "", ""},
    {Key::Ctrl, 'd', DeleteOrEof, "C-d",
     "delete the character, or quit on an empty line"},
    {Key::Ctrl, 'b', BackwardChar, "C-b, Left", "back one character"},
    {Key::Left, 0, BackwardChar, "", ""},
    {Key::Ctrl, 'f', ForwardChar, "C-f, Right", "forward one character"},
    {Key::Right, 0, ForwardChar, "", ""},
    {Key::Meta, 'b', BackwardWord, "M-b, C-Left", "back one word"},
    {Key::WordLeft, 0, BackwardWord, "", ""},
    {Key::Meta, 'f', ForwardWord, "M-f, C-Right", "forward one word"},
    {Key::WordRight, 0, ForwardWord, "", ""},
    {Key::Ctrl, 'a', LineStart, "C-a, Home", "start of line"},
    {Key::Home, 0, LineStart, "", ""},
    {Key::Ctrl, 'e', LineEnd, "C-e, End", "end of line"},
    {Key::End, 0, LineEnd, "", ""},
    {Key::Backspace, 0, DeleteBackward, "Backspace",
     "delete the character before the cursor"},
    {Key::Delete, 0, DeleteForward, "Delete",
     "delete the character at the cursor"},
    {Key::Ctrl, 'k', KillToEnd, "C-k", "kill to the end of the line"},
    {Key::Ctrl, 'u', KillToStart, "C-u", "kill to the start of the line"},
    {Key::MetaBackspace, 0, KillWordBackward, "M-Backspace",
     "kill the word before the cursor"},
    {Key::Meta, 'd', KillWordForward, "M-d", "kill the word after the cursor"},
    {Key::Ctrl, 'w', KillSpaceWordBackward, "C-w",
     "kill back to the previous space"},
    {Key::Ctrl, 'y', Yank, "C-y", "insert the last killed text"},
    {Key::Ctrl, 't', Transpose, "C-t", "swap the two characters at the cursor"},
    {Key::Meta, 'u', UpcaseWord, "M-u", "upper-case the word"},
    {Key::Meta, 'l', DowncaseWord, "M-l", "lower-case the word"},
    {Key::Ctrl, 'p', HistoryPrevious, "C-p, Up", "previous history line"},
    {Key::Up, 0, HistoryPrevious, "", ""},
    {Key::Ctrl, 'n', HistoryNext, "C-n, Down", "next history line"},
    {Key::Down, 0, HistoryNext, "", ""},
    {Key::Meta, '<', HistoryFirst, "M-<, PageUp", "oldest history line"},
    {Key::PageUp, 0, HistoryFirst, "", ""},
    {Key::Meta, '>', HistoryLast, "M->, PageDown", "back to the line being typed"},
    {Key::PageDown, 0, HistoryLast, "", ""},
    {Key::Ctrl, 'r', SearchBackward, "C-r",
     "search history backward as you type"},
    {Key::Tab, 0, Complete, "Tab",
     "complete the word; twice lists the choices"},
    {Key::Ctrl, 'l', ClearScreen, "C-l", "clear the screen"},
};

EditAction action_for(const KeyPress& k) {
  for (const KeyBinding& b : kBindings) {
    if (b.key == k.key && b.ch == k.ch) {
      return b.action;
    }
  }
  return None;
}

bool is_continuation(char c) {
  return (static_cast<unsigned char>(c) & 0xc0) == 0x80;
}

// Screen cells, taking each character as one cell wide.
size_t cells(std::string_view s) {
  size_t n = 0;
  for (char c : s) {
    if (!is_continuation(c)) {
      n++;
    }
  }
  return n;
}

bool is_word_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' ||
         (static_cast<unsigned char>(c) & 0x80) != 0;
}

std::string cursor_move(char direction, size_t n) {
  return n == 0 ? std::string() : std::format("\033[{}{}", n, direction);
}

}  // namespace

std::span<const KeyBinding> key_bindings() { return kBindings; }

size_t LineEditor::previous_char(size_t pos) const {
  if (pos == 0) {
    return 0;
  }
  pos--;
  while (pos > 0 && is_continuation(buf_[pos])) {
    pos--;
  }
  return pos;
}

size_t LineEditor::next_char(size_t pos) const {
  if (pos >= buf_.size()) {
    return buf_.size();
  }
  pos++;
  while (pos < buf_.size() && is_continuation(buf_[pos])) {
    pos++;
  }
  return pos;
}

size_t LineEditor::word_start(size_t pos) const {
  while (pos > 0 && !is_word_char(buf_[pos - 1])) {
    pos--;
  }
  while (pos > 0 && is_word_char(buf_[pos - 1])) {
    pos--;
  }
  return pos;
}

size_t LineEditor::word_end(size_t pos) const {
  while (pos < buf_.size() && !is_word_char(buf_[pos])) {
    pos++;
  }
  while (pos < buf_.size() && is_word_char(buf_[pos])) {
    pos++;
  }
  return pos;
}

void LineEditor::bell() { term_.write("\a"); }

void LineEditor::render(std::string_view prompt, std::string_view text,
                        size_t cursor_bytes) {
  size_t cols = static_cast<size_t>(std::max(term_.columns(), 2));
  size_t prompt_cells = cells(prompt);
  size_t end_total = prompt_cells + cells(text);
  size_t cur_total = prompt_cells + cells(text.substr(0, cursor_bytes));

  std::string out = cursor_move('A', cursor_row_);
  out.push_back('\r');
  out += prompt;
  out += text;
  // A terminal holds the cursor on the last column after filling it. A
  // space wraps it for real, so row arithmetic below stays true.
  if (end_total > 0 && end_total % cols == 0) {
    out += " \r";
  }
  out += "\033[J";
  if (cur_total != end_total) {
    out += cursor_move('A', end_total / cols - cur_total / cols);
    out.push_back('\r');
    out += cursor_move('C', cur_total % cols);
  }
  term_.write(out);
  cursor_row_ = cur_total / cols;
  shown_cells_ = end_total;
}

void LineEditor::redraw() { render(prompt_, buf_, cursor_); }

void LineEditor::move_to_end() {
  size_t cols = static_cast<size_t>(std::max(term_.columns(), 2));
  size_t end_row = shown_cells_ / cols;
  if (end_row > cursor_row_) {
    term_.write(cursor_move('B', end_row - cursor_row_));
  }
  cursor_row_ = 0;
  shown_cells_ = 0;
}

void LineEditor::insert(std::string_view text) {
  buf_.insert(cursor_, text);
  cursor_ += text.size();
}

void LineEditor::erase(size_t from, size_t to, bool kill) {
  if (from >= to) {
    return;
  }
  if (kill) {
    // Kills in a row build one piece of text, in the order it read.
    std::string piece = buf_.substr(from, to - from);
    if (!last_was_kill_) {
      kill_ = piece;
    } else if (to <= cursor_) {
      kill_ = piece + kill_;
    } else {
      kill_ += piece;
    }
  }
  buf_.erase(from, to - from);
  cursor_ = from;
}

void LineEditor::recase_word(bool upper) {
  size_t end = word_end(cursor_);
  for (size_t i = cursor_; i < end; i++) {
    char c = buf_[i];
    if (upper && c >= 'a' && c <= 'z') {
      buf_[i] = static_cast<char>(c - 'a' + 'A');
    } else if (!upper && c >= 'A' && c <= 'Z') {
      buf_[i] = static_cast<char>(c - 'A' + 'a');
    }
  }
  cursor_ = end;
}

void LineEditor::show_history(size_t index) {
  if (index > history_.size()) {
    return;
  }
  if (history_index_ == history_.size()) {
    draft_ = buf_;
  }
  history_index_ = index;
  buf_ = index == history_.size() ? draft_ : history_.at(index);
  cursor_ = buf_.size();
}

void LineEditor::list_candidates(const std::vector<std::string>& candidates,
                                 size_t word_start) {
  constexpr size_t kMaxListed = 100;
  // Show only the part being completed: "info re" lists "registers".
  size_t cut = 0;
  if (word_start < cursor_) {
    std::string_view word(buf_.data() + word_start, cursor_ - word_start);
    size_t sep = word.find_last_of("/:");
    cut = sep == std::string_view::npos ? 0 : sep + 1;
  }
  size_t widest = 0;
  size_t shown = std::min(candidates.size(), kMaxListed);
  for (size_t i = 0; i < shown; i++) {
    widest = std::max(widest, cells(candidates[i]) - std::min(cut, candidates[i].size()));
  }
  size_t cols = static_cast<size_t>(std::max(term_.columns(), 2));
  size_t per_row = std::max<size_t>(1, cols / (widest + 2));
  move_to_end();
  std::string out = "\r\n";
  for (size_t i = 0; i < shown; i++) {
    std::string_view item = candidates[i];
    item.remove_prefix(std::min(cut, item.size()));
    out += item;
    bool last_in_row = (i + 1) % per_row == 0 || i + 1 == shown;
    if (last_in_row) {
      out += "\r\n";
    } else {
      out.append(widest + 2 - cells(item), ' ');
    }
  }
  if (candidates.size() > shown) {
    out += std::format("... and {} more\r\n", candidates.size() - shown);
  }
  term_.write(out);
}

void LineEditor::complete() {
  if (!completer_) {
    bell();
    return;
  }
  Completion c = completer_(buf_, cursor_);
  if (c.candidates.empty() || c.start > cursor_) {
    bell();
    return;
  }
  std::sort(c.candidates.begin(), c.candidates.end());
  c.candidates.erase(std::unique(c.candidates.begin(), c.candidates.end()),
                     c.candidates.end());
  std::string common = c.candidates.front();
  for (const std::string& cand : c.candidates) {
    size_t n = 0;
    while (n < common.size() && n < cand.size() && common[n] == cand[n]) {
      n++;
    }
    common.resize(n);
  }
  size_t typed = cursor_ - c.start;
  if (common.size() > typed) {
    buf_.replace(c.start, typed, common);
    cursor_ = c.start + common.size();
    if (c.candidates.size() == 1 && common.back() != '/' &&
        (cursor_ == buf_.size() || buf_[cursor_] != ' ')) {
      insert(" ");
    }
    return;
  }
  if (c.candidates.size() == 1) {
    if (cursor_ == buf_.size()) {
      insert(" ");
    }
    return;
  }
  if (last_was_complete_) {
    list_candidates(c.candidates, c.start);
  } else {
    bell();
  }
}

KeyPress LineEditor::reverse_search(bool* accepted) {
  std::string saved = buf_;
  size_t saved_cursor = cursor_;
  std::string needle;
  size_t match = history_.size();  // history_.size(): no match yet
  bool failing = false;
  *accepted = false;
  for (;;) {
    std::string label = std::format("({}reverse-i-search)`{}': ",
                                    failing ? "failing " : "", needle);
    render(label, buf_, cursor_);
    KeyPress k = term_.read_key();
    if (k.key == Key::Char) {
      needle += k.text;
      // The current match may still fit the longer text.
      auto hit = history_.search_backward(
          needle, match == history_.size() ? match : match + 1);
      failing = !hit.has_value();
      if (hit) {
        match = *hit;
        buf_ = history_.at(match);
        cursor_ = buf_.find(needle);
      }
      continue;
    }
    if (k.key == Key::Ctrl && k.ch == 'r') {
      auto hit = history_.search_backward(needle, match);
      failing = !hit.has_value();
      if (hit) {
        match = *hit;
        buf_ = history_.at(match);
        cursor_ = buf_.find(needle);
      }
      continue;
    }
    if (k.key == Key::Backspace) {
      if (!needle.empty()) {
        needle.pop_back();
        while (!needle.empty() && is_continuation(needle.back())) {
          needle.pop_back();
        }
      }
      auto hit = needle.empty()
                     ? std::optional<size_t>()
                     : history_.search_backward(needle, history_.size());
      failing = !needle.empty() && !hit.has_value();
      if (hit) {
        match = *hit;
        buf_ = history_.at(match);
        cursor_ = buf_.find(needle);
      } else if (needle.empty()) {
        match = history_.size();
        buf_ = saved;
        cursor_ = saved_cursor;
      }
      continue;
    }
    if (k.key == Key::Interrupt || (k.key == Key::Ctrl && k.ch == 'g')) {
      buf_ = saved;
      cursor_ = saved_cursor;
      return KeyPress{};
    }
    // Any other key keeps the match and then acts as usual.
    if (cursor_ > buf_.size()) {
      cursor_ = buf_.size();
    }
    if (match != history_.size()) {
      history_index_ = match;
      *accepted = true;
    }
    return k;
  }
}

LineEditor::Outcome LineEditor::apply(EditAction action) {
  bool was_kill = last_was_kill_;
  last_was_kill_ = false;
  switch (action) {
    case None:
      bell();
      break;
    case Accept:
      return Outcome::Accept;
    case Interrupt:
      return Outcome::Interrupt;
    case EndOfFile:
      return Outcome::Eof;
    case DeleteOrEof:
      if (buf_.empty()) {
        return Outcome::Eof;
      }
      erase(cursor_, next_char(cursor_), false);
      break;
    case BackwardChar:
      cursor_ = previous_char(cursor_);
      break;
    case ForwardChar:
      cursor_ = next_char(cursor_);
      break;
    case BackwardWord:
      cursor_ = word_start(cursor_);
      break;
    case ForwardWord:
      cursor_ = word_end(cursor_);
      break;
    case LineStart:
      cursor_ = 0;
      break;
    case LineEnd:
      cursor_ = buf_.size();
      break;
    case DeleteBackward:
      erase(previous_char(cursor_), cursor_, false);
      break;
    case DeleteForward:
      erase(cursor_, next_char(cursor_), false);
      break;
    case KillToEnd:
      last_was_kill_ = was_kill;
      erase(cursor_, buf_.size(), true);
      last_was_kill_ = true;
      break;
    case KillToStart:
      last_was_kill_ = was_kill;
      erase(0, cursor_, true);
      last_was_kill_ = true;
      break;
    case KillWordBackward:
      last_was_kill_ = was_kill;
      erase(word_start(cursor_), cursor_, true);
      last_was_kill_ = true;
      break;
    case KillWordForward:
      last_was_kill_ = was_kill;
      erase(cursor_, word_end(cursor_), true);
      last_was_kill_ = true;
      break;
    case KillSpaceWordBackward: {
      size_t from = cursor_;
      while (from > 0 && buf_[from - 1] == ' ') {
        from--;
      }
      while (from > 0 && buf_[from - 1] != ' ') {
        from--;
      }
      last_was_kill_ = was_kill;
      erase(from, cursor_, true);
      last_was_kill_ = true;
      break;
    }
    case Yank:
      insert(kill_);
      break;
    case Transpose: {
      // At the end of the line the two characters before the cursor swap.
      size_t right = cursor_ == buf_.size() ? previous_char(cursor_) : cursor_;
      size_t left = previous_char(right);
      size_t end = next_char(right);
      if (left == right || right == end) {
        bell();
        break;
      }
      std::string a = buf_.substr(left, right - left);
      std::string b = buf_.substr(right, end - right);
      buf_.replace(left, end - left, b + a);
      cursor_ = end;
      break;
    }
    case UpcaseWord:
      recase_word(true);
      break;
    case DowncaseWord:
      recase_word(false);
      break;
    case HistoryPrevious:
      if (history_index_ == 0) {
        bell();
      } else {
        show_history(history_index_ - 1);
      }
      break;
    case HistoryNext:
      if (history_index_ >= history_.size()) {
        bell();
      } else {
        show_history(history_index_ + 1);
      }
      break;
    case HistoryFirst:
      if (history_.size() != 0) {
        show_history(0);
      }
      break;
    case HistoryLast:
      show_history(history_.size());
      break;
    case SearchBackward:
      break;  // handled in read_line: it reads keys of its own
    case Complete:
      complete();
      break;
    case ClearScreen:
      term_.write("\033[H\033[2J");
      cursor_row_ = 0;
      break;
  }
  return Outcome::Continue;
}

LineResult LineEditor::read_line(std::string_view prompt) {
  LineResult result;
  if (!term_.interactive()) {
    if (!term_.read_plain_line(&result.text)) {
      result.status = LineStatus::Eof;
    }
    return result;
  }

  prompt_ = prompt;
  buf_.clear();
  draft_.clear();
  cursor_ = 0;
  cursor_row_ = 0;
  shown_cells_ = 0;
  history_index_ = history_.size();
  last_was_kill_ = false;
  last_was_complete_ = false;

  term_.enter_raw();
  redraw();
  Outcome outcome = Outcome::Continue;
  while (outcome == Outcome::Continue) {
    KeyPress k = term_.read_key();
    EditAction action = action_for(k);
    if (action == SearchBackward) {
      bool accepted = false;
      k = reverse_search(&accepted);
      redraw();
      if (k.key == Key::None) {
        continue;
      }
      action = action_for(k);
    }
    if (k.key == Key::Char) {
      insert(k.text);
      last_was_kill_ = false;
      last_was_complete_ = false;
    } else if (k.key == Key::None) {
      continue;  // an escape sequence this editor does not know
    } else {
      outcome = apply(action);
      last_was_complete_ = action == Complete;
    }
    if (outcome == Outcome::Continue) {
      redraw();
    }
  }
  move_to_end();
  term_.write(outcome == Outcome::Interrupt ? "^C\r\n" : "\r\n");
  term_.leave_raw();

  switch (outcome) {
    case Outcome::Eof:
      result.status = LineStatus::Eof;
      break;
    case Outcome::Interrupt:
      result.status = LineStatus::Interrupted;
      break;
    default:
      result.text = buf_;
      break;
  }
  return result;
}

}  // namespace davedb
