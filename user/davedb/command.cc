// SPDX-License-Identifier: Apache-2.0

#include "command.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace davedb {

namespace {

constexpr int kMaxAliasDepth = 8;

bool has_alias(const CommandSpec& spec, std::string_view word) {
  std::string_view rest = spec.aliases;
  while (!rest.empty()) {
    size_t sp = rest.find(' ');
    if (rest.substr(0, sp) == word) {
      return true;
    }
    rest = sp == std::string_view::npos ? std::string_view()
                                        : rest.substr(sp + 1);
  }
  return false;
}

// The command name ends at a blank or at the "/" of "print/x".
size_t command_name_length(std::string_view line) {
  size_t n = 0;
  if (!line.empty() && line[0] == '!') {
    return 1;
  }
  while (n < line.size() && line[n] != ' ' && line[n] != '\t' &&
         line[n] != '/') {
    n++;
  }
  return n;
}

void add_matching(std::vector<std::string>* out, std::string_view candidate,
                  std::string_view prefix) {
  if (candidate.starts_with(prefix) && !candidate.empty()) {
    out->emplace_back(candidate);
  }
}

void complete_commands(std::span<const CommandSpec> table,
                       std::string_view prefix,
                       std::vector<std::string>* out) {
  for (const CommandSpec& c : table) {
    add_matching(out, c.name, prefix);
  }
}

void complete_files(std::string_view word, std::vector<std::string>* out) {
  size_t slash = word.rfind('/');
  std::string dir = slash == std::string_view::npos
                        ? std::string(".")
                        : slash == 0 ? std::string("/")
                                     : std::string(word.substr(0, slash));
  std::string_view leaf =
      slash == std::string_view::npos ? word : word.substr(slash + 1);
  std::string_view shown_dir =
      slash == std::string_view::npos ? std::string_view()
                                      : word.substr(0, slash + 1);
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) {
    return;
  }
  while (dirent* ent = readdir(d)) {
    std::string_view name = ent->d_name;
    if (name == "." || name == ".." || !name.starts_with(leaf)) {
      continue;
    }
    std::string full = std::string(shown_dir) + std::string(name);
    struct stat st {};
    std::string path = dir + "/" + std::string(name);
    if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      full.push_back('/');
    }
    out->push_back(std::move(full));
  }
  closedir(d);
}

void complete_symbols(Debugger& dbg, std::string_view prefix, bool functions,
                      bool variables, std::vector<std::string>* out) {
  if (!dbg.has_program()) {
    return;
  }
  const Image& img = dbg.image();
  if (functions) {
    for (const Symbol& s : img.symbols()) {
      if (s.func) {
        add_matching(out, s.name, prefix);
      }
    }
    for (const Function& f : img.functions()) {
      add_matching(out, f.name, prefix);
    }
  }
  if (variables) {
    uint64_t pc = 0;
    bool have_pc = false;
    if (dbg.live()) {
      if (auto frame = dbg.selected_frame()) {
        pc = dbg.to_file(frame->lookup_pc());
        have_pc = true;
      }
    }
    for (const Variable& v : img.variables()) {
      if (v.global() || (have_pc && pc >= v.lo && pc < v.hi)) {
        add_matching(out, v.name, prefix);
      }
    }
  }
}

}  // namespace

std::string_view trim(std::string_view text) {
  size_t a = text.find_first_not_of(" \t\r\n");
  if (a == std::string_view::npos) {
    return {};
  }
  return text.substr(a, text.find_last_not_of(" \t\r\n") - a + 1);
}

std::string_view first_word(std::string_view text, std::string_view* rest) {
  text = trim(text);
  size_t end = text.find_first_of(" \t");
  if (end == std::string_view::npos) {
    *rest = {};
    return text;
  }
  *rest = trim(text.substr(end));
  return text.substr(0, end);
}

std::string_view category_title(Category category) {
  switch (category) {
    case Category::Running:
      return "Running the program";
    case Category::Breakpoints:
      return "Breakpoints";
    case Category::Stack:
      return "Examining the stack";
    case Category::Data:
      return "Examining data and source";
    case Category::Files:
      return "Files";
    case Category::Support:
      return "The debugger itself";
  }
  return "";
}

Result<const CommandSpec*> find_command(std::span<const CommandSpec> table,
                                        std::string_view word,
                                        std::string_view what) {
  for (const CommandSpec& c : table) {
    if (c.name == word || has_alias(c, word)) {
      return &c;
    }
  }
  const CommandSpec* found = nullptr;
  std::string matches;
  int count = 0;
  for (const CommandSpec& c : table) {
    if (!c.name.starts_with(word)) {
      continue;
    }
    found = &c;
    count++;
    if (!matches.empty()) {
      matches += ", ";
    }
    matches += c.name;
  }
  if (count == 1) {
    return found;
  }
  if (count == 0) {
    return fail("Undefined {}: \"{}\".  Try \"help\".", what, word);
  }
  return fail("Ambiguous {} \"{}\": {}.", what, word, matches);
}

Interpreter::Interpreter(Debugger& dbg, Output& out, Terminal& term,
                         Settings& settings)
    : dbg_(dbg),
      out_(out),
      term_(term),
      settings_(settings),
      editor_(term, history_) {
  editor_.set_completer([this](std::string_view line, size_t cursor) {
    return complete(line, cursor);
  });
  apply_settings();
}

void Interpreter::apply_settings() {
  history_.set_limit(
      static_cast<size_t>(settings_.number(SettingId::HistorySize)));
  out_.set_paging(settings_.flag(SettingId::Pagination));
  out_.set_height(settings_.number(SettingId::Height));
}

std::string Interpreter::history_path() const {
  std::string path = settings_.text(SettingId::HistoryFile);
  if (path.starts_with("~/")) {
    const char* home = getenv("HOME");
    path = std::string(home != nullptr && home[0] != 0 ? home : "/") +
           path.substr(1);
  }
  return path;
}

void Interpreter::load_history() {
  if (settings_.flag(SettingId::HistorySave)) {
    (void)history_.load(history_path());
  }
}

void Interpreter::save_history() {
  if (settings_.flag(SettingId::HistorySave) && term_.interactive()) {
    (void)history_.save(history_path());
  }
}

void Interpreter::queue(std::string_view script, std::string_view separators) {
  std::vector<std::string> lines;
  while (!script.empty()) {
    size_t cut = script.find_first_of(separators);
    lines.emplace_back(script.substr(0, cut));
    script = cut == std::string_view::npos ? std::string_view()
                                           : script.substr(cut + 1);
  }
  // In front of what is already queued, in the order written.
  pending_.insert(pending_.begin(), lines.begin(), lines.end());
}

Status Interpreter::source(const std::string& path) {
  FILE* f = fopen(path.c_str(), "r");
  if (f == nullptr) {
    return fail_errno(path);
  }
  std::string text;
  char buf[1024];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    text.append(buf, n);
  }
  fclose(f);
  queue(text);
  return {};
}

void Interpreter::quit(int status) {
  done_ = true;
  status_ = status;
}

bool Interpreter::next_line(std::string_view prompt, std::string* line,
                            bool* from_tty) {
  if (!pending_.empty()) {
    *line = std::move(pending_.front());
    pending_.pop_front();
    *from_tty = false;
    return true;
  }
  if (batch_) {
    return false;
  }
  for (;;) {
    LineResult r = editor_.read_line(prompt);
    if (r.status == LineStatus::Interrupted) {
      continue;  // Ctrl-C drops the line and asks again
    }
    if (r.status == LineStatus::Eof) {
      return false;
    }
    *line = std::move(r.text);
    *from_tty = term_.interactive();
    return true;
  }
}

bool Interpreter::confirm(std::string_view question, bool from_tty) {
  if (!from_tty || !term_.interactive() ||
      !settings_.flag(SettingId::Confirm)) {
    return true;
  }
  for (;;) {
    LineResult r = editor_.read_line(std::format("{} (y or n) ", question));
    if (r.status != LineStatus::Ok) {
      return false;
    }
    std::string_view answer = trim(r.text);
    if (answer == "y" || answer == "Y" || answer == "yes") {
      return true;
    }
    if (answer == "n" || answer == "N" || answer == "no") {
      return false;
    }
    out_.println("Please answer y or n.");
  }
}

Result<std::vector<std::string>> Interpreter::read_block() {
  std::vector<std::string> lines;
  for (;;) {
    std::string line;
    bool from_tty = false;
    if (!next_line(">", &line, &from_tty)) {
      return fail("Input ended before \"end\".");
    }
    if (trim(line) == "end") {
      return lines;
    }
    lines.emplace_back(trim(line));
  }
}

Status Interpreter::execute(std::string_view line, bool from_tty) {
  line = trim(line);
  if (line.empty()) {
    if (!from_tty || repeat_.empty()) {
      return {};
    }
    // Copy: running the command replaces repeat_.
    std::string again = repeat_;
    return execute(again, true);
  }
  if (line[0] == '#') {
    return {};
  }

  std::string expanded;
  for (int depth = 0;; depth++) {
    size_t n = command_name_length(line);
    std::string_view word = line.substr(0, n);
    auto alias = aliases_.find(word);
    if (alias == aliases_.end()) {
      break;
    }
    if (depth >= kMaxAliasDepth) {
      return fail("Alias \"{}\" expands to itself.", word);
    }
    expanded = alias->second + std::string(line.substr(n));
    line = trim(expanded);
  }

  size_t name_length = command_name_length(line);
  std::string_view word = line.substr(0, name_length);
  std::string_view args = trim(line.substr(name_length));

  if (auto macro = macros_.find(word); macro != macros_.end()) {
    pending_.insert(pending_.begin(), macro->second.begin(),
                    macro->second.end());
    repeat_.clear();
    return {};
  }

  auto found = find_command(command_table(), word, "command");
  if (!found) {
    return std::unexpected(found.error());
  }
  const CommandSpec* spec = *found;
  std::string path(spec->name);
  while (!spec->subcommands.empty()) {
    std::string_view rest;
    std::string_view sub = first_word(args, &rest);
    if (sub.empty()) {
      if (spec->handler != nullptr) {
        break;
      }
      std::string names;
      for (const CommandSpec& c : spec->subcommands) {
        names += names.empty() ? "" : ", ";
        names += c.name;
      }
      return fail("\"{}\" must be followed by one of: {}.", path, names);
    }
    auto next = find_command(spec->subcommands, sub,
                             std::format("{} subcommand", path));
    if (!next) {
      return std::unexpected(next.error());
    }
    spec = *next;
    path += " " + std::string(spec->name);
    args = rest;
  }

  if ((spec->flags & kNeedsProgram) != 0 && !dbg_.has_program()) {
    return fail("No program loaded.  Use \"file PROGRAM\".");
  }
  if ((spec->flags & kNeedsProcess) != 0 && !dbg_.live()) {
    return fail("The program is not being run.");
  }
  if (from_tty) {
    repeat_ = (spec->flags & kRepeat) != 0       ? std::string(line)
              : (spec->flags & kRepeatBare) != 0 ? path
                                                 : std::string();
  }
  CommandContext ctx{*this, dbg_, out_, args, from_tty};
  return spec->handler(ctx);
}

int Interpreter::run() {
  while (!done_) {
    // What a breakpoint was told to do when hit comes before more input.
    std::vector<std::string> on_stop = dbg_.take_stop_commands();
    pending_.insert(pending_.begin(), on_stop.begin(), on_stop.end());

    std::string line;
    bool from_tty = false;
    if (!next_line(settings_.text(SettingId::Prompt), &line, &from_tty)) {
      if (term_.interactive() && !batch_) {
        out_.println("quit");
      }
      break;
    }
    if (from_tty) {
      history_.add(line);
    }
    out_.begin_command();
    if (auto ok = execute(line, from_tty); !ok) {
      out_.println("{}", ok.error().message);
      errors_++;
    }
  }
  if (!done_ && batch_ && errors_ != 0) {
    status_ = 1;
  }
  return status_;
}

Completion Interpreter::complete(std::string_view line, size_t cursor) {
  Completion result;
  std::string_view text = line.substr(0, cursor);
  size_t lead = text.find_first_not_of(" \t");
  if (lead == std::string_view::npos) {
    lead = text.size();
  }
  size_t name_end = lead + command_name_length(text.substr(lead));

  // Still inside the command name.
  if (name_end == text.size()) {
    std::string_view prefix = text.substr(lead);
    result.start = lead;
    complete_commands(command_table(), prefix, &result.candidates);
    for (const auto& [name, value] : aliases_) {
      add_matching(&result.candidates, name, prefix);
    }
    for (const auto& [name, body] : macros_) {
      add_matching(&result.candidates, name, prefix);
    }
    return result;
  }

  std::string_view word = text.substr(lead, name_end - lead);
  if (auto alias = aliases_.find(word); alias != aliases_.end()) {
    std::string_view ignored;
    word = first_word(alias->second, &ignored);
  }
  auto found = find_command(command_table(), word, "command");
  if (!found) {
    return result;
  }
  const CommandSpec* spec = *found;

  // Walk down through complete subcommand words.
  size_t at = name_end;
  for (;;) {
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) {
      at++;
    }
    if (spec->subcommands.empty()) {
      break;
    }
    size_t end = at;
    while (end < text.size() && text[end] != ' ' && text[end] != '\t') {
      end++;
    }
    if (end == text.size()) {
      result.start = at;
      complete_commands(spec->subcommands, text.substr(at),
                        &result.candidates);
      if (!result.candidates.empty() || spec->handler == nullptr) {
        return result;
      }
      break;
    }
    auto next =
        find_command(spec->subcommands, text.substr(at, end - at), "");
    if (!next) {
      break;
    }
    spec = *next;
    at = end;
  }

  // The last word of the argument, by what the command takes.
  size_t start = text.size();
  auto word_from = [&](auto is_part) {
    while (start > at && is_part(text[start - 1])) {
      start--;
    }
    return text.substr(start);
  };
  auto not_blank = [](char c) { return c != ' ' && c != '\t'; };
  switch (spec->completes) {
    case ArgKind::None:
      break;
    case ArgKind::Command: {
      std::string_view prefix = word_from(not_blank);
      complete_commands(command_table(), prefix, &result.candidates);
      break;
    }
    case ArgKind::File:
      complete_files(word_from(not_blank), &result.candidates);
      break;
    case ArgKind::Signal: {
      std::string_view prefix = word_from(not_blank);
      for (int sig = 1; sig < kSignalCount; sig++) {
        std::string_view name = signal_name(sig);
        if (name != "SIG?") {
          add_matching(&result.candidates, name, prefix);
        }
      }
      break;
    }
    case ArgKind::Setting: {
      // Setting names can be two words: complete from the argument start.
      start = at;
      std::string_view prefix = text.substr(at);
      for (const SettingSpec& s : Settings::specs()) {
        add_matching(&result.candidates, s.name, prefix);
      }
      break;
    }
    case ArgKind::BreakpointId: {
      std::string_view prefix = word_from(not_blank);
      for (const Breakpoint& b : dbg_.breakpoints().all()) {
        if (!b.internal()) {
          add_matching(&result.candidates, std::to_string(b.id), prefix);
        }
      }
      break;
    }
    case ArgKind::Location: {
      std::string_view prefix = word_from([](char c) {
        return c != ' ' && c != '\t' && c != '*';
      });
      complete_symbols(dbg_, prefix, true, false, &result.candidates);
      if (dbg_.has_program()) {
        for (const std::string& file : dbg_.image().files()) {
          std::string_view base = base_name(file);
          if (!base.empty() && base.starts_with(prefix)) {
            result.candidates.push_back(std::string(base) + ":");
          }
        }
      }
      break;
    }
    case ArgKind::Expression: {
      std::string_view prefix = word_from([](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == ':' || c == '$';
      });
      if (prefix.starts_with("$")) {
        for (int reg = 0; reg <= kRegPstate; reg++) {
          add_matching(&result.candidates, "$" + register_name(reg), prefix);
        }
        add_matching(&result.candidates, "$fp", prefix);
        add_matching(&result.candidates, "$lr", prefix);
        for (const auto& [name, value] : dbg_.convenience()) {
          add_matching(&result.candidates, "$" + name, prefix);
        }
      } else if (!prefix.empty()) {
        complete_symbols(dbg_, prefix, true, true, &result.candidates);
      }
      break;
    }
  }
  result.start = start;
  return result;
}

}  // namespace davedb
