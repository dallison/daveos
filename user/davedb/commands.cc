// SPDX-License-Identifier: Apache-2.0
// Every command: the handlers first, then the tables that name them.

#include "command.h"
#include "disasm.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>

namespace davedb {

namespace {

using Ctx = CommandContext;

// --- Argument helpers --------------------------------------------------------

Result<int> parse_number(std::string_view text, std::string_view what) {
  text = trim(text);
  if (text.empty()) {
    return fail("{} is needed.", what);
  }
  long n = 0;
  for (char c : text) {
    if (c < '0' || c > '9' || n > 100000000) {
      return fail("{} must be a number, not \"{}\".", what, text);
    }
    n = n * 10 + (c - '0');
  }
  return static_cast<int>(n);
}

// "/FMT" in front of an argument: the text between the slash and the
// first blank.
std::string_view take_format(std::string_view* args) {
  if (args->empty() || (*args)[0] != '/') {
    return {};
  }
  size_t end = args->find_first_of(" \t");
  std::string_view fmt = args->substr(1, end == std::string_view::npos
                                             ? std::string_view::npos
                                             : end - 1);
  *args = end == std::string_view::npos ? std::string_view()
                                        : trim(args->substr(end));
  return fmt;
}

// Splits program arguments on blanks. Quotes group, a backslash escapes.
std::vector<std::string> split_arguments(std::string_view text) {
  std::vector<std::string> out;
  std::string current;
  bool in_word = false;
  char quote = 0;
  for (size_t i = 0; i < text.size(); i++) {
    char c = text[i];
    if (quote != 0) {
      if (c == quote) {
        quote = 0;
      } else {
        current.push_back(c);
      }
      continue;
    }
    if (c == '"' || c == '\'') {
      quote = c;
      in_word = true;
    } else if (c == '\\' && i + 1 < text.size()) {
      current.push_back(text[++i]);
      in_word = true;
    } else if (c == ' ' || c == '\t') {
      if (in_word) {
        out.push_back(std::move(current));
        current.clear();
        in_word = false;
      }
    } else {
      current.push_back(c);
      in_word = true;
    }
  }
  if (in_word) {
    out.push_back(std::move(current));
  }
  return out;
}

// Breakpoint numbers from "1 3 5". Empty text gives an empty list.
Result<std::vector<int>> parse_ids(std::string_view text) {
  std::vector<int> ids;
  std::string_view rest = text;
  while (!trim(rest).empty()) {
    std::string_view word = first_word(rest, &rest);
    auto id = parse_number(word, "A breakpoint number");
    if (!id) {
      return std::unexpected(id.error());
    }
    ids.push_back(*id);
  }
  return ids;
}

const SettingSpec& setting_spec(SettingId id) {
  for (const SettingSpec& s : Settings::specs()) {
    if (s.id == id) {
      return s;
    }
  }
  return Settings::specs().front();
}

// --- Running -----------------------------------------------------------------

Status start_program(Ctx& c, bool stop_at_main) {
  if (c.dbg.live()) {
    if (!c.shell.confirm("The program being debugged has been started "
                         "already.\nStart it from the beginning?",
                         c.from_tty)) {
      return fail("Program not restarted.");
    }
    if (auto ok = c.dbg.kill(); !ok) {
      return ok;
    }
  }
  if (!c.args.empty()) {
    (void)c.dbg.settings().set(setting_spec(SettingId::Args), c.args);
  }
  return c.dbg.run(split_arguments(c.dbg.settings().text(SettingId::Args)),
                   stop_at_main);
}

Status cmd_run(Ctx& c) { return start_program(c, false); }

Status cmd_start(Ctx& c) { return start_program(c, true); }

Status cmd_continue(Ctx& c) {
  if (!c.args.empty()) {
    // "continue N": pass the breakpoint here N-1 more times.
    auto n = parse_number(c.args, "A count");
    if (!n) {
      return std::unexpected(n.error());
    }
    uint64_t pc = c.dbg.to_file(c.dbg.inferior().pc());
    for (Breakpoint& b : c.dbg.breakpoints().all()) {
      if (!b.internal() && b.addr == pc && *n > 1) {
        b.ignore = *n - 1;
        c.out.println("Will ignore next {} crossings of breakpoint {}.  "
                      "Continuing.",
                      b.ignore, b.id);
      }
    }
  }
  return c.dbg.resume();
}

Result<int> step_count(Ctx& c) {
  if (c.args.empty()) {
    return 1;
  }
  return parse_number(c.args, "A count");
}

Status cmd_step(Ctx& c) {
  auto n = step_count(c);
  return n ? c.dbg.step_line(false, *n) : Status(std::unexpected(n.error()));
}

Status cmd_next(Ctx& c) {
  auto n = step_count(c);
  return n ? c.dbg.step_line(true, *n) : Status(std::unexpected(n.error()));
}

Status cmd_stepi(Ctx& c) {
  auto n = step_count(c);
  return n ? c.dbg.step_instruction(false, *n)
           : Status(std::unexpected(n.error()));
}

Status cmd_nexti(Ctx& c) {
  auto n = step_count(c);
  return n ? c.dbg.step_instruction(true, *n)
           : Status(std::unexpected(n.error()));
}

Status cmd_finish(Ctx& c) { return c.dbg.finish(); }

Result<uint64_t> one_location(Ctx& c, std::string_view spec) {
  auto where = c.dbg.resolve_location(spec);
  if (!where) {
    return std::unexpected(where.error());
  }
  if (where->size() != 1) {
    return fail("\"{}\" is {} places; give a FILE:LINE or *ADDRESS.", spec,
                where->size());
  }
  return where->front();
}

Status cmd_until(Ctx& c) {
  if (c.args.empty()) {
    return c.dbg.until(std::nullopt);
  }
  auto where = one_location(c, c.args);
  return where ? c.dbg.until(*where) : Status(std::unexpected(where.error()));
}

Status cmd_advance(Ctx& c) {
  if (c.args.empty()) {
    return fail("A location is needed: advance LOCATION.");
  }
  return cmd_until(c);
}

Status cmd_jump(Ctx& c) {
  if (c.args.empty()) {
    return fail("A location is needed: jump LOCATION.");
  }
  auto where = one_location(c, c.args);
  return where ? c.dbg.jump(*where) : Status(std::unexpected(where.error()));
}

Status cmd_signal(Ctx& c) {
  if (c.args.empty()) {
    return fail("A signal is needed: signal SIGNAL, or signal 0 for none.");
  }
  int sig = 0;
  if (c.args != "0") {
    sig = signal_number(c.args);
    if (sig == 0) {
      return fail("Unknown signal \"{}\".", c.args);
    }
    c.out.println("Continuing with signal {}.", signal_name(sig));
  } else {
    c.out.println("Continuing with no signal.");
  }
  c.dbg.set_pending_signal(sig);
  return c.dbg.resume();
}

Status cmd_kill(Ctx& c) {
  if (!c.shell.confirm("Kill the program being debugged?", c.from_tty)) {
    return fail("Not confirmed.");
  }
  if (auto ok = c.dbg.kill(); !ok) {
    return ok;
  }
  c.out.println("[Program killed]");
  return {};
}

Status cmd_attach(Ctx& c) {
  auto pid = parse_number(c.args, "A process id");
  if (!pid) {
    return std::unexpected(pid.error());
  }
  if (c.dbg.live()) {
    if (!c.shell.confirm("A program is being debugged already.  Kill it?",
                         c.from_tty)) {
      return fail("Not confirmed.");
    }
    if (auto ok = c.dbg.kill(); !ok) {
      return ok;
    }
  }
  return c.dbg.attach(static_cast<pid_t>(*pid));
}

Status cmd_detach(Ctx& c) { return c.dbg.detach(); }

Status cmd_handle(Ctx& c) {
  std::string_view rest;
  std::string_view name = first_word(c.args, &rest);
  int sig = signal_number(name);
  if (sig == 0) {
    return fail("Usage: handle SIGNAL [stop|nostop] [print|noprint] "
                "[pass|nopass].");
  }
  SignalPolicy& policy = c.dbg.signal_policy(sig);
  while (!rest.empty()) {
    std::string_view word = first_word(rest, &rest);
    if (word == "stop") {
      policy.stop = true;
      policy.print = true;
    } else if (word == "nostop") {
      policy.stop = false;
    } else if (word == "print") {
      policy.print = true;
    } else if (word == "noprint") {
      policy.print = false;
      policy.stop = false;
    } else if (word == "pass" || word == "noignore") {
      policy.pass = true;
    } else if (word == "nopass" || word == "ignore") {
      policy.pass = false;
    } else {
      return fail("Unknown action \"{}\": stop, nostop, print, noprint, "
                  "pass or nopass.",
                  word);
    }
  }
  c.out.println("{:<12}{:<6}{:<7}{:<6}{}", "Signal", "Stop", "Print", "Pass",
                "Description");
  c.out.println("{:<12}{:<6}{:<7}{:<6}{}", signal_name(sig),
                policy.stop ? "Yes" : "No", policy.print ? "Yes" : "No",
                policy.pass ? "Yes" : "No", signal_description(sig));
  return {};
}

// --- Breakpoints -------------------------------------------------------------

std::string breakpoint_place(Debugger& dbg, uint64_t file_addr) {
  uint64_t shown = dbg.live() ? dbg.to_process(file_addr) : file_addr;
  const LineEntry* row = dbg.image().line_at(file_addr);
  std::string s = std::format("{:#x}", shown);
  if (row != nullptr) {
    s += std::format(": file {}, line {}.",
                     base_name(dbg.image().file_name(row->file)), row->line);
  } else {
    std::string name = dbg.image().name_at(file_addr);
    if (!name.empty()) {
      s += ": " + name;
    }
  }
  return s;
}

Status set_breakpoint(Ctx& c, bool temporary) {
  // "LOCATION if CONDITION"
  std::string_view spec = c.args;
  std::string_view condition;
  if (spec.starts_with("if ")) {
    condition = trim(spec.substr(3));
    spec = {};
  } else if (size_t at = spec.find(" if "); at != std::string_view::npos) {
    condition = trim(spec.substr(at + 4));
    spec = trim(spec.substr(0, at));
  }
  auto where = c.dbg.resolve_location(spec);
  if (!where) {
    return std::unexpected(where.error());
  }
  for (uint64_t addr : *where) {
    if ((addr & 3) != 0) {
      return fail("{:#x} is not an instruction address.", addr);
    }
    Breakpoint& b = c.dbg.breakpoints().add(
        addr, spec.empty() ? std::format("*{:#x}", addr) : std::string(spec),
        temporary);
    b.condition = std::string(condition);
    c.out.println("{} {} at {}", temporary ? "Temporary breakpoint"
                                           : "Breakpoint",
                  b.id, breakpoint_place(c.dbg, addr));
  }
  return {};
}

Status cmd_break(Ctx& c) { return set_breakpoint(c, false); }

Status cmd_tbreak(Ctx& c) { return set_breakpoint(c, true); }

Status cmd_delete(Ctx& c) {
  BreakpointTable& table = c.dbg.breakpoints();
  auto ids = parse_ids(c.args);
  if (!ids) {
    return std::unexpected(ids.error());
  }
  if (ids->empty()) {
    if (table.empty_of_user()) {
      return {};
    }
    if (!c.shell.confirm("Delete all breakpoints?", c.from_tty)) {
      return fail("Not confirmed.");
    }
    std::erase_if(table.all(),
                  [](const Breakpoint& b) { return !b.internal(); });
    return {};
  }
  for (int id : *ids) {
    if (id <= 0 || !table.remove(id)) {
      return fail("No breakpoint number {}.", id);
    }
  }
  return {};
}

Status cmd_clear(Ctx& c) {
  auto where = c.dbg.resolve_location(c.args);
  if (!where) {
    return std::unexpected(where.error());
  }
  std::string deleted;
  std::erase_if(c.dbg.breakpoints().all(), [&](const Breakpoint& b) {
    bool here = !b.internal() &&
                std::find(where->begin(), where->end(), b.addr) != where->end();
    if (here) {
      deleted += std::format(" {}", b.id);
    }
    return here;
  });
  if (deleted.empty()) {
    return fail("No breakpoint at {}.", c.args.empty() ? "this line" : c.args);
  }
  c.out.println("Deleted breakpoint{}", deleted);
  return {};
}

Status set_enabled(Ctx& c, bool enabled) {
  auto ids = parse_ids(c.args);
  if (!ids) {
    return std::unexpected(ids.error());
  }
  if (ids->empty()) {
    for (Breakpoint& b : c.dbg.breakpoints().all()) {
      if (!b.internal()) {
        b.enabled = enabled;
      }
    }
    return {};
  }
  for (int id : *ids) {
    Breakpoint* b = id > 0 ? c.dbg.breakpoints().find(id) : nullptr;
    if (b == nullptr) {
      return fail("No breakpoint number {}.", id);
    }
    b->enabled = enabled;
  }
  return {};
}

Status cmd_enable(Ctx& c) { return set_enabled(c, true); }

Status cmd_disable(Ctx& c) { return set_enabled(c, false); }

Result<Breakpoint*> breakpoint_argument(Ctx& c, std::string_view* rest) {
  std::string_view word = first_word(c.args, rest);
  auto id = parse_number(word, "A breakpoint number");
  if (!id) {
    return std::unexpected(id.error());
  }
  Breakpoint* b = *id > 0 ? c.dbg.breakpoints().find(*id) : nullptr;
  if (b == nullptr) {
    return fail("No breakpoint number {}.", *id);
  }
  return b;
}

Status cmd_condition(Ctx& c) {
  std::string_view rest;
  auto b = breakpoint_argument(c, &rest);
  if (!b) {
    return std::unexpected(b.error());
  }
  (*b)->condition = std::string(rest);
  if (rest.empty()) {
    c.out.println("Breakpoint {} now unconditional.", (*b)->id);
  }
  return {};
}

Status cmd_ignore(Ctx& c) {
  std::string_view rest;
  auto b = breakpoint_argument(c, &rest);
  if (!b) {
    return std::unexpected(b.error());
  }
  auto count = parse_number(rest, "A count");
  if (!count) {
    return std::unexpected(count.error());
  }
  (*b)->ignore = *count;
  c.out.println("Will ignore next {} crossings of breakpoint {}.", *count,
                (*b)->id);
  return {};
}

Status cmd_commands(Ctx& c) {
  Breakpoint* b = nullptr;
  if (c.args.empty()) {
    for (Breakpoint& each : c.dbg.breakpoints().all()) {
      if (!each.internal()) {
        b = &each;  // the newest
      }
    }
    if (b == nullptr) {
      return fail("No breakpoints.");
    }
  } else {
    std::string_view rest;
    auto found = breakpoint_argument(c, &rest);
    if (!found) {
      return std::unexpected(found.error());
    }
    b = *found;
  }
  int id = b->id;
  if (c.from_tty) {
    c.out.println("Type commands for breakpoint {}, one per line.  End with "
                  "a line saying just \"end\".",
                  id);
  }
  auto block = c.shell.read_block();
  if (!block) {
    return std::unexpected(block.error());
  }
  // Reading the block may have run nothing, but look the breakpoint up
  // again rather than trust a pointer across it.
  if (Breakpoint* again = c.dbg.breakpoints().find(id)) {
    again->commands = std::move(*block);
  }
  return {};
}

// --- Stack -------------------------------------------------------------------

Status cmd_backtrace(Ctx& c) {
  auto frames = c.dbg.frames();
  if (!frames) {
    return std::unexpected(frames.error());
  }
  size_t limit = frames->size();
  if (!c.args.empty()) {
    auto n = parse_number(c.args, "A frame count");
    if (!n) {
      return std::unexpected(n.error());
    }
    limit = std::min(limit, static_cast<size_t>(*n));
  }
  // Copy: printing a frame may read source, never the frame list, but the
  // span must not outlive a refresh either way.
  std::vector<Frame> copy(frames->begin(), frames->end());
  for (size_t i = 0; i < limit; i++) {
    c.dbg.print_frame(copy[i], false);
  }
  if (limit < copy.size()) {
    c.out.println("(More stack frames follow...)");
  }
  return {};
}

Status show_selected_frame(Ctx& c) {
  auto frame = c.dbg.selected_frame();
  if (!frame) {
    return std::unexpected(frame.error());
  }
  c.dbg.print_frame(*frame, true);
  return {};
}

Status cmd_frame(Ctx& c) {
  if (!c.args.empty()) {
    auto n = parse_number(c.args, "A frame number");
    if (!n) {
      return std::unexpected(n.error());
    }
    if (auto ok = c.dbg.select_frame(*n); !ok) {
      return ok;
    }
  }
  return show_selected_frame(c);
}

Status move_frame(Ctx& c, int direction) {
  auto n = step_count(c);
  if (!n) {
    return std::unexpected(n.error());
  }
  auto frames = c.dbg.frames();
  if (!frames) {
    return std::unexpected(frames.error());
  }
  int target = c.dbg.selected_level() + direction * *n;
  if (direction > 0 && target >= static_cast<int>(frames->size())) {
    return fail("Initial frame selected; you cannot go up.");
  }
  if (auto ok = c.dbg.select_frame(target); !ok) {
    return ok;
  }
  return show_selected_frame(c);
}

Status cmd_up(Ctx& c) { return move_frame(c, 1); }

Status cmd_down(Ctx& c) { return move_frame(c, -1); }

// --- Data --------------------------------------------------------------------

Result<char> print_format(std::string_view fmt) {
  if (fmt.empty()) {
    return '\0';
  }
  if (fmt.size() != 1 ||
      std::string_view("xduotcas").find(fmt[0]) == std::string_view::npos) {
    return fail("Unknown format \"/{}\": one of x d u o t c a s.", fmt);
  }
  return fmt[0];
}

Status cmd_print(Ctx& c) {
  std::string_view args = c.args;
  auto format = print_format(take_format(&args));
  if (!format) {
    return std::unexpected(format.error());
  }
  Evaluator eval(c.dbg);
  auto& history = c.dbg.value_history();
  Value v;
  if (args.empty()) {
    if (history.empty()) {
      return fail("An expression is needed: print EXPRESSION.");
    }
    v = history.back();
  } else {
    auto result = eval.evaluate(args);
    if (!result) {
      return std::unexpected(result.error());
    }
    v = *result;
  }
  history.push_back(v);
  c.out.println("${} = {}", history.size(), eval.format(v, *format));
  return {};
}

Status cmd_set(Ctx& c);

Status cmd_whatis(Ctx& c) {
  Evaluator eval(c.dbg);
  auto v = eval.evaluate(c.args);
  if (!v) {
    return std::unexpected(v.error());
  }
  c.out.println("type = {}", eval.type_name(*v));
  return {};
}

Status cmd_ptype(Ctx& c) {
  Evaluator eval(c.dbg);
  int type = -1;
  int stars = 0;
  // A type name, else the type of an expression.
  int named = c.dbg.has_program() ? c.dbg.image().find_type(c.args) : -1;
  if (named >= 0) {
    type = named;
  } else {
    auto v = eval.evaluate(c.args);
    if (!v) {
      return std::unexpected(v.error());
    }
    type = v->type;
    stars = v->stars;
  }
  Value shape;
  shape.type = type;
  shape.stars = stars;
  const Image* img = c.dbg.has_program() ? &c.dbg.image() : nullptr;
  const Type* t = img != nullptr && stars == 0
                      ? img->type(img->strip_type(type))
                      : nullptr;
  if (t == nullptr || (t->kind != TypeKind::Struct &&
                       t->kind != TypeKind::Enum)) {
    c.out.println("type = {}", eval.type_name(shape));
    return {};
  }
  if (t->kind == TypeKind::Enum) {
    std::string names;
    for (const Member& m : t->members) {
      names += names.empty() ? "" : ", ";
      names += std::format("{} = {}", m.name, m.offset);
    }
    c.out.println("type = enum {} {{{}}}", t->name, names);
    return {};
  }
  c.out.println("type = struct {} {{", t->name);
  for (const Member& m : t->members) {
    c.out.println("    {} {};  /* offset {}, size {} */",
                  img->type_name(m.type), m.name, m.offset,
                  img->type_size(m.type));
  }
  c.out.println("}}  /* size {} */", t->size);
  return {};
}

// What "x" remembers between uses, so a bare "x" carries on.
struct ExamineState {
  char format = 'x';
  uint32_t unit = 4;
  int count = 1;
  uint64_t next = 0;
  bool have_next = false;
};

ExamineState g_examine;

Status cmd_examine(Ctx& c) {
  std::string_view args = c.args;
  std::string_view fmt = take_format(&args);
  ExamineState& st = g_examine;
  int count = 0;
  bool have_count = false;
  bool unit_given = false;
  for (char ch : fmt) {
    if (ch >= '0' && ch <= '9') {
      count = count * 10 + (ch - '0');
      have_count = true;
      if (count > 65536) {
        return fail("Too many units.");
      }
    } else if (std::string_view("xduotcasi").find(ch) !=
               std::string_view::npos) {
      st.format = ch;
    } else if (ch == 'b' || ch == 'h' || ch == 'w' || ch == 'g') {
      st.unit = ch == 'b' ? 1 : ch == 'h' ? 2 : ch == 'w' ? 4 : 8;
      unit_given = true;
    } else {
      return fail("Unknown format letter \"{}\": N, then one of x d u o t c "
                  "a s i, then one of b h w g.",
                  ch);
    }
  }
  st.count = have_count ? std::max(count, 1) : 1;
  if (st.format == 'a') {
    st.unit = 8;
  } else if (st.format == 'c' && !unit_given) {
    st.unit = 1;
  }

  Evaluator eval(c.dbg);
  uint64_t addr = 0;
  if (!args.empty()) {
    auto v = eval.evaluate(args);
    if (!v) {
      return std::unexpected(v.error());
    }
    // An object in memory is examined where it lives; a number or a
    // pointer is the address itself.
    const Image* img = c.dbg.has_program() ? &c.dbg.image() : nullptr;
    const Type* t = img != nullptr && v->stars == 0
                        ? img->type(img->strip_type(v->type))
                        : nullptr;
    bool aggregate = t != nullptr && (t->kind == TypeKind::Struct ||
                                      t->kind == TypeKind::Array);
    addr = aggregate ? v->addr : v->bits;
  } else if (st.have_next) {
    addr = st.next;
  } else {
    return fail("An address is needed: x/NFU ADDRESS.");
  }

  Inferior& inf = c.dbg.inferior();
  if (st.format == 'i') {
    // One instruction per line. The stopped pc is marked "=>", as in gdb.
    uint64_t pc = 0;
    if (auto frames = c.dbg.frames(); frames && !frames->empty()) {
      pc = (*frames)[0].pc;
    }
    for (int i = 0; i < st.count; i++) {
      uint8_t bytes[4] = {};
      Status ok = inf.read(addr, std::span<uint8_t>(bytes, sizeof(bytes)));
      if (!ok) {
        return ok;
      }
      Instruction insn = disassemble_aarch64(bytes, addr);
      std::string text = insn.text;
      if (insn.has_target) {
        std::string target = c.dbg.symbolize(insn.target);
        if (!target.starts_with("0x")) {
          text += std::format(" <{}>", target);
        }
      }
      c.out.println("{}{:#x} <{}>:\t{}", addr == pc ? "=> " : "   ", addr,
                    c.dbg.symbolize(addr), text);
      addr += insn.size;
    }
  } else if (st.format == 's') {
    for (int i = 0; i < st.count; i++) {
      auto text = inf.read_cstring(addr, 4096);
      if (!text) {
        return std::unexpected(text.error());
      }
      Value pointer;
      pointer.bits = addr;
      c.out.println("{:#x}:\t{}", addr, eval.format(pointer, 's'));
      addr += text->size() + 1;
    }
  } else {
    int per_line = st.unit == 8 ? 2 : st.unit == 4 ? 4 : 8;
    if (st.format == 'a' || st.format == 't') {
      per_line = st.format == 'a' ? 1 : std::min(per_line, 2);
    }
    for (int i = 0; i < st.count; i++) {
      uint64_t raw = 0;
      auto ok = inf.read(addr, std::span<uint8_t>(
                                   reinterpret_cast<uint8_t*>(&raw), st.unit));
      if (!ok) {
        if (i % per_line != 0) {
          c.out.println("");
        }
        return ok;
      }
      if (i % per_line == 0) {
        c.out.print("{:#x} <{}>:", addr, c.dbg.symbolize(addr));
      }
      std::string item;
      switch (st.format) {
        case 'x':
          item = st.unit == 1   ? std::format("{:#04x}", raw)
                 : st.unit == 2 ? std::format("{:#06x}", raw)
                 : st.unit == 4 ? std::format("{:#010x}", raw)
                                : std::format("{:#018x}", raw);
          break;
        case 'd': {
          uint64_t sign = st.unit < 8 ? 1ull << (st.unit * 8 - 1) : 0;
          int64_t value = st.unit < 8 && (raw & sign) != 0
                              ? static_cast<int64_t>(raw | (~0ull << (st.unit * 8)))
                              : static_cast<int64_t>(raw);
          item = std::format("{}", value);
          break;
        }
        default: {
          Value v;
          v.bits = raw;
          item = eval.format(v, st.format);
          break;
        }
      }
      c.out.print("\t{}", item);
      if ((i + 1) % per_line == 0 || i + 1 == st.count) {
        c.out.println("");
      }
      addr += st.unit;
    }
  }
  st.next = addr;
  st.have_next = true;
  return {};
}

Status cmd_display(Ctx& c) {
  std::string_view args = c.args;
  auto format = print_format(take_format(&args));
  if (!format) {
    return std::unexpected(format.error());
  }
  if (args.empty()) {
    c.dbg.show_displays();
    return {};
  }
  Evaluator eval(c.dbg);
  if (c.dbg.live()) {
    // Refuse an expression that does not even parse.
    auto v = eval.evaluate(args);
    if (!v) {
      return std::unexpected(v.error());
    }
    int id = c.dbg.add_display(std::string(args), *format);
    c.out.println("{}: {} = {}", id, args, eval.format(*v, *format));
    return {};
  }
  (void)c.dbg.add_display(std::string(args), *format);
  return {};
}

Status cmd_undisplay(Ctx& c) {
  auto ids = parse_ids(c.args);
  if (!ids) {
    return std::unexpected(ids.error());
  }
  auto& displays = c.dbg.displays();
  if (ids->empty()) {
    if (!displays.empty() &&
        !c.shell.confirm("Delete all auto-display expressions?", c.from_tty)) {
      return fail("Not confirmed.");
    }
    displays.clear();
    return {};
  }
  for (int id : *ids) {
    size_t before = displays.size();
    std::erase_if(displays, [&](const Display& d) { return d.id == id; });
    if (displays.size() == before) {
      return fail("No display number {}.", id);
    }
  }
  return {};
}

Status cmd_list(Ctx& c) {
  Debugger& dbg = c.dbg;
  int size = dbg.settings().number(SettingId::ListSize);
  std::string_view args = c.args;
  if (args.empty()) {
    if (dbg.list_file.empty()) {
      dbg.reset_list_position();
    }
    if (dbg.list_file.empty()) {
      return fail("No source position.  Try \"list FUNCTION\" or "
                  "\"list FILE:LINE\".");
    }
    return dbg.list_lines(dbg.list_file, dbg.list_line,
                          dbg.list_line + size - 1, 0);
  }
  // "FIRST,LAST" in the current file.
  if (size_t comma = args.find(','); comma != std::string_view::npos) {
    auto first = parse_number(args.substr(0, comma), "A first line");
    auto last = parse_number(args.substr(comma + 1), "A last line");
    if (!first || !last) {
      return fail("Usage: list FIRST,LAST with two line numbers.");
    }
    if (dbg.list_file.empty()) {
      dbg.reset_list_position();
    }
    if (dbg.list_file.empty()) {
      return fail("No source file to list from.");
    }
    return dbg.list_lines(dbg.list_file, *first, *last, 0);
  }
  auto where = dbg.resolve_location(args);
  if (!where) {
    return std::unexpected(where.error());
  }
  const LineEntry* row = dbg.image().line_at(where->front());
  if (row == nullptr) {
    return fail("No line number information for \"{}\".", args);
  }
  int first = std::max(1, row->line - size / 2);
  return dbg.list_lines(dbg.image().file_name(row->file), first,
                        first + size - 1, row->line);
}

// --- info --------------------------------------------------------------------

Status info_breakpoints(Ctx& c) {
  if (c.dbg.breakpoints().empty_of_user()) {
    c.out.println("No breakpoints.");
    return {};
  }
  c.out.println("{:<4}{:<11}{:<5}{:<4}{:<19}{}", "Num", "Type", "Disp", "Enb",
                "Address", "What");
  for (const Breakpoint& b : c.dbg.breakpoints().all()) {
    if (b.internal()) {
      continue;
    }
    uint64_t shown = c.dbg.live() ? c.dbg.to_process(b.addr) : b.addr;
    std::string what = c.dbg.has_program()
                           ? c.dbg.describe(c.dbg.to_process(b.addr))
                           : std::string();
    // describe() leads with the address when it is not a line start.
    if (what.starts_with("0x")) {
      what.erase(0, what.find(" in ") + 4);
    }
    c.out.println("{:<4}{:<11}{:<5}{:<4}{:#018x} in {}", b.id, "breakpoint",
                  b.temporary ? "del" : "keep", b.enabled ? "y" : "n", shown,
                  what);
    if (!b.condition.empty()) {
      c.out.println("\tstop only if {}", b.condition);
    }
    if (b.hits != 0) {
      c.out.println("\tbreakpoint already hit {} time{}", b.hits,
                    b.hits == 1 ? "" : "s");
    }
    if (b.ignore != 0) {
      c.out.println("\tignore next {} hits", b.ignore);
    }
    for (const std::string& line : b.commands) {
      c.out.println("        {}", line);
    }
  }
  return {};
}

Status info_registers(Ctx& c) {
  const Registers& regs = c.dbg.inferior().regs();
  auto show = [&](int reg) {
    uint64_t v = reg == kRegSp       ? regs.sp
                 : reg == kRegPc     ? regs.pc
                 : reg == kRegPstate ? regs.pstate
                                     : regs.regs[reg];
    std::string extra;
    if (reg == kRegPc || reg == kLinkRegister) {
      extra = "<" + c.dbg.symbolize(v) + ">";
    } else if (reg == kRegPstate) {
      extra = std::format("{}{}{}{}", (v >> 31) & 1 ? "N" : "-",
                          (v >> 30) & 1 ? "Z" : "-", (v >> 29) & 1 ? "C" : "-",
                          (v >> 28) & 1 ? "V" : "-");
    } else if (reg != kRegSp && reg != kFramePointer) {
      extra = std::format("{}", static_cast<int64_t>(v));
    }
    c.out.println("{:<8}{:<#20x}{}", register_name(reg), v, extra);
  };
  if (c.args.empty()) {
    for (int reg = 0; reg <= kRegPstate; reg++) {
      show(reg);
    }
    return {};
  }
  std::string_view rest = c.args;
  while (!rest.empty()) {
    std::string_view name = first_word(rest, &rest);
    if (name.starts_with("$")) {
      name.remove_prefix(1);
    }
    bool narrow = false;
    int reg = register_number(name, &narrow);
    if (reg < 0) {
      return fail("Invalid register \"{}\".", name);
    }
    show(reg);
  }
  return {};
}

Status info_frame(Ctx& c) {
  auto frames = c.dbg.frames();
  if (!frames) {
    return std::unexpected(frames.error());
  }
  size_t level = static_cast<size_t>(c.dbg.selected_level());
  Frame frame = (*frames)[level];
  bool has_caller = level + 1 < frames->size();
  Frame caller = has_caller ? (*frames)[level + 1] : Frame{};
  c.out.println("Stack level {}, frame pointer {:#x}:", frame.level, frame.fp);
  c.out.println(" pc = {:#x} in {}", frame.pc,
                c.dbg.describe(frame.lookup_pc(), true).substr(22));
  if (frame.level == 0) {
    c.out.println(" sp = {:#x}", frame.sp);
  }
  if (has_caller) {
    c.out.println(" called by frame at {:#x}, saved pc = {:#x} <{}>",
                  caller.fp, caller.pc, c.dbg.symbolize(caller.pc));
  } else {
    c.out.println(" this is the outermost frame");
  }
  return {};
}

Status info_scope(Ctx& c, bool want_params) {
  auto frame = c.dbg.selected_frame();
  if (!frame) {
    return std::unexpected(frame.error());
  }
  if (!c.dbg.has_program()) {
    return fail("No symbol table is loaded.");
  }
  const Image& img = c.dbg.image();
  uint64_t pc = c.dbg.to_file(frame->lookup_pc());
  Evaluator eval(c.dbg);
  std::vector<std::string> seen;
  for (const Variable& v : img.variables()) {
    if (v.global() || v.param != want_params || pc < v.lo || pc >= v.hi ||
        std::find(seen.begin(), seen.end(), v.name) != seen.end()) {
      continue;
    }
    seen.push_back(v.name);
    // The innermost declaration of the name, as "print" would pick.
    const Variable* best = img.variable_at(v.name, pc);
    auto value = c.dbg.variable_value(*best, *frame);
    c.out.println("{} = {}", v.name,
                  value ? eval.format(*value)
                        : "<" + value.error().message + ">");
  }
  if (seen.empty()) {
    c.out.println("{}", want_params ? "No arguments." : "No locals.");
  }
  return {};
}

Status info_locals(Ctx& c) { return info_scope(c, false); }

Status info_args(Ctx& c) { return info_scope(c, true); }

Status info_threads(Ctx& c) {
  std::vector<pid_t> threads = c.dbg.inferior().threads();
  pid_t stopped = c.dbg.inferior().stop().tid;
  if (threads.empty()) {
    threads.push_back(c.dbg.inferior().pid());
  }
  if (stopped == 0 && threads.size() == 1) {
    stopped = threads.front();
  }
  c.out.println("  {:<8}{}", "Thread", "Where");
  for (pid_t tid : threads) {
    bool current = tid == stopped;
    c.out.println("{} {:<8}{}", current ? "*" : " ", tid,
                  current ? c.dbg.describe(c.dbg.inferior().pc(), true)
                          : std::string("(stopped)"));
  }
  if (threads.size() > 1) {
    c.out.println("Registers and the stack are those of the thread marked "
                  "*.");
  }
  return {};
}

Status info_signals(Ctx& c) {
  c.out.println("{:<12}{:<6}{:<7}{:<6}{}", "Signal", "Stop", "Print", "Pass",
                "Description");
  for (int sig = 1; sig < kSignalCount; sig++) {
    if (std::string_view(signal_name(sig)) == "SIG?") {
      continue;
    }
    if (!c.args.empty() && signal_number(c.args) != sig) {
      continue;
    }
    const SignalPolicy& p = c.dbg.signal_policy(sig);
    c.out.println("{:<12}{:<6}{:<7}{:<6}{}", signal_name(sig),
                  p.stop ? "Yes" : "No", p.print ? "Yes" : "No",
                  p.pass ? "Yes" : "No", signal_description(sig));
  }
  return {};
}

Status info_symbol(Ctx& c) {
  Evaluator eval(c.dbg);
  auto v = eval.evaluate(c.args);
  if (!v) {
    return std::unexpected(v.error());
  }
  std::string name = c.dbg.symbolize(v->bits);
  if (name.starts_with("0x")) {
    return fail("No symbol matches {}.", c.args);
  }
  c.out.println("{} in {}", name, base_name(c.dbg.program_path()));
  return {};
}

Status info_address(Ctx& c) {
  const Image& img = c.dbg.image();
  uint64_t pc = 0;
  if (c.dbg.live()) {
    if (auto frame = c.dbg.selected_frame()) {
      pc = c.dbg.to_file(frame->lookup_pc());
    }
  }
  if (const Variable* v = img.variable_at(c.args, pc)) {
    switch (v->kind) {
      case LocKind::FrameBase:
        c.out.println("Symbol \"{}\" is a variable at frame offset {}.",
                      v->name, v->offset);
        return {};
      case LocKind::RegOffset:
        c.out.println("Symbol \"{}\" is a variable at ${}{:+}.", v->name,
                      register_name(v->reg), v->offset);
        return {};
      case LocKind::Reg:
        c.out.println("Symbol \"{}\" is a variable in register ${}.", v->name,
                      register_name(v->reg));
        return {};
      case LocKind::Address:
        c.out.println("Symbol \"{}\" is static storage at address {:#x}.",
                      v->name,
                      c.dbg.live()
                          ? c.dbg.to_process(static_cast<uint64_t>(v->offset))
                          : static_cast<uint64_t>(v->offset));
        return {};
      case LocKind::None:
        c.out.println("Symbol \"{}\" has no location here (optimized out).",
                      v->name);
        return {};
    }
  }
  auto addr = img.address_of(c.args);
  if (!addr) {
    return fail("No symbol \"{}\" in current context.", c.args);
  }
  c.out.println("Symbol \"{}\" is at {:#x} in {}.", c.args,
                c.dbg.live() ? c.dbg.to_process(*addr) : *addr,
                base_name(c.dbg.program_path()));
  return {};
}

Status info_line(Ctx& c) {
  auto where = c.dbg.resolve_location(c.args);
  if (!where) {
    return std::unexpected(where.error());
  }
  for (uint64_t addr : *where) {
    const LineEntry* row = c.dbg.image().line_at(addr);
    uint64_t shown = c.dbg.live() ? c.dbg.to_process(addr) : addr;
    if (row == nullptr) {
      c.out.println("No line number information for address {:#x} <{}>.",
                    shown, c.dbg.symbolize(c.dbg.to_process(addr)));
      continue;
    }
    c.out.println("Line {} of \"{}\" is at address {:#x} <{}>.", row->line,
                  c.dbg.image().file_name(row->file), shown,
                  c.dbg.symbolize(c.dbg.to_process(addr)));
  }
  return {};
}

Status info_source(Ctx& c) {
  if (c.dbg.list_file.empty()) {
    c.dbg.reset_list_position();
  }
  if (c.dbg.list_file.empty()) {
    c.out.println("No current source file.");
    return {};
  }
  c.out.println("Current source file is {}", c.dbg.list_file);
  auto lines = c.dbg.source(c.dbg.list_file);
  if (lines) {
    c.out.println("Contains {} lines.", lines->size());
  } else {
    c.out.println("The file is not on this system; \"directory DIR\" adds a "
                  "place to look.");
  }
  for (const std::string& dir : c.dbg.source_directories()) {
    c.out.println("Source directory: {}", dir);
  }
  return {};
}

Status info_sources(Ctx& c) {
  for (const std::string& file : c.dbg.image().files()) {
    if (!file.empty() && file.find(c.args) != std::string::npos) {
      c.out.println("{}", file);
    }
  }
  return {};
}

Status info_functions(Ctx& c) {
  std::vector<std::pair<std::string, uint64_t>> found;
  for (const Symbol& s : c.dbg.image().symbols()) {
    if (s.func && s.name.find(c.args) != std::string::npos) {
      found.emplace_back(s.name, s.value);
    }
  }
  std::sort(found.begin(), found.end());
  found.erase(std::unique(found.begin(), found.end()), found.end());
  for (const auto& [name, addr] : found) {
    c.out.println("{:#018x}  {}", c.dbg.live() ? c.dbg.to_process(addr) : addr,
                  name);
    if (c.out.cut()) {
      break;
    }
  }
  if (found.empty()) {
    c.out.println("No functions match \"{}\".", c.args);
  }
  return {};
}

Status info_variables(Ctx& c) {
  std::vector<std::pair<std::string, uint64_t>> found;
  const Image& img = c.dbg.image();
  for (const Variable& v : img.variables()) {
    if (v.global() && v.kind == LocKind::Address &&
        v.name.find(c.args) != std::string::npos) {
      found.emplace_back(
          std::format("{} {}", img.type_name(v.type), v.name),
          static_cast<uint64_t>(v.offset));
    }
  }
  std::sort(found.begin(), found.end());
  found.erase(std::unique(found.begin(), found.end()), found.end());
  for (const auto& [text, addr] : found) {
    c.out.println("{:#018x}  {}", c.dbg.live() ? c.dbg.to_process(addr) : addr,
                  text);
    if (c.out.cut()) {
      break;
    }
  }
  if (found.empty()) {
    c.out.println("No global variables match \"{}\".", c.args);
  }
  return {};
}

Status info_display(Ctx& c) {
  if (c.dbg.displays().empty()) {
    c.out.println("There are no auto-display expressions now.");
    return {};
  }
  for (const Display& d : c.dbg.displays()) {
    c.out.println("{}: {}{}", d.id,
                  d.format != 0 ? std::format("/{} ", d.format)
                                : std::string(),
                  d.expression);
  }
  return {};
}

Status info_proc(Ctx& c) {
  const Inferior& inf = c.dbg.inferior();
  c.out.println("process {}{}", inf.pid(),
                inf.attached() ? " (attached)" : "");
  c.out.println("exe = {}", inf.exe_path());
  c.out.println("load bias = {:#x}", c.dbg.bias());
  c.out.println("{:<18} {:<18} {:<5} {}", "Start", "End", "Perm", "Name");
  for (const Mapping& m : inf.mappings()) {
    c.out.println("{:#018x} {:#018x} {:<5} {}", m.lo, m.hi, m.perms, m.name);
    if (c.out.cut()) {
      break;
    }
  }
  return {};
}

Status info_program(Ctx& c) {
  if (!c.dbg.has_program()) {
    c.out.println("No program loaded.");
    return {};
  }
  const Image& img = c.dbg.image();
  c.out.println("Program: {}", c.dbg.program_path());
  c.out.println("{} functions and {} source files have debug information; "
                "{} symbols.",
                img.functions().size(),
                img.files().empty() ? 0 : img.files().size() - 1,
                img.symbols().size());
  if (!c.dbg.live()) {
    c.out.println("The program is not being run.");
    return {};
  }
  const StopEvent& stop = c.dbg.inferior().stop();
  c.out.println("Debugging process {}, stopped at {}.", c.dbg.inferior().pid(),
                c.dbg.describe(c.dbg.inferior().pc(), true));
  if (stop.signal != 0 && stop.signal != SIGTRAP) {
    c.out.println("It stopped at signal {}, {}.", signal_name(stop.signal),
                  signal_description(stop.signal));
  }
  if (c.dbg.pending_signal() != 0) {
    c.out.println("It will be given {} when it resumes.",
                  signal_name(c.dbg.pending_signal()));
  }
  return {};
}

// --- Files -------------------------------------------------------------------

Status cmd_file(Ctx& c) {
  if (c.args.empty()) {
    return fail("A program is needed: file PROGRAM.");
  }
  if (c.dbg.live()) {
    if (!c.shell.confirm("A program is being debugged already.  Kill it?",
                         c.from_tty)) {
      return fail("Not confirmed.");
    }
    if (auto ok = c.dbg.kill(); !ok) {
      return ok;
    }
  }
  if (auto ok = c.dbg.load_program(std::string(c.args)); !ok) {
    return ok;
  }
  // Addresses from the old program mean nothing in this one.
  c.dbg.breakpoints().clear();
  const Image& img = c.dbg.image();
  c.out.println("Reading symbols from {}...{}", c.dbg.program_path(),
                img.has_debug_info() ? "" : " (no debugging information)");
  return {};
}

Status cmd_directory(Ctx& c) {
  if (c.args.empty()) {
    if (c.dbg.source_directories().empty()) {
      c.out.println("No source directories.  Paths in the debug information "
                    "are used as they are.");
    }
    for (const std::string& dir : c.dbg.source_directories()) {
      c.out.println("{}", dir);
    }
    return {};
  }
  c.dbg.add_source_directory(std::string(c.args));
  return {};
}

Status cmd_cd(Ctx& c) {
  const char* home = getenv("HOME");
  std::string dir = c.args.empty() ? std::string(home != nullptr ? home : "/")
                                   : std::string(c.args);
  if (chdir(dir.c_str()) != 0) {
    return fail_errno(dir);
  }
  return {};
}

Status cmd_pwd(Ctx& c) {
  char buf[512];
  if (getcwd(buf, sizeof(buf)) == nullptr) {
    return fail_errno("getcwd");
  }
  c.out.println("Working directory {}.", buf);
  return {};
}

Status cmd_source(Ctx& c) {
  if (c.args.empty()) {
    return fail("A file is needed: source FILE.");
  }
  return c.shell.source(std::string(c.args));
}

Status cmd_shell(Ctx& c) {
  std::string command(c.args);
  pid_t pid = fork();
  if (pid < 0) {
    return fail_errno("fork");
  }
  if (pid == 0) {
    if (command.empty()) {
      execl("/bin/sh", "sh", static_cast<char*>(nullptr));
    } else {
      execl("/bin/sh", "sh", "-c", command.c_str(),
            static_cast<char*>(nullptr));
    }
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  clear_interrupt();
  if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
    return fail("Cannot run /bin/sh.");
  }
  return {};
}

// --- The debugger itself -----------------------------------------------------

Status cmd_set(Ctx& c) {
  std::string_view args = c.args;
  if (args.empty()) {
    return fail("Usage: set SETTING VALUE, or set var EXPRESSION.  \"show\" "
                "lists the settings.");
  }
  std::string_view rest;
  std::string_view word = first_word(args, &rest);
  bool expression = word == "var" || word == "variable";
  if (expression) {
    args = rest;
  }
  if (!expression) {
    std::string_view value;
    auto spec = Settings::find(args, &value);
    if (spec) {
      if ((*spec)->type != SettingType::String) {
        value = trim(value);
      }
      if (auto ok = c.dbg.settings().set(**spec, value); !ok) {
        return ok;
      }
      c.shell.apply_settings();
      return {};
    }
    // "set x = 3" and "set $pc = ..." are assignments.
    if (args.find('=') == std::string_view::npos) {
      return std::unexpected(spec.error());
    }
  }
  Evaluator eval(c.dbg);
  auto v = eval.evaluate(args);
  if (!v) {
    return std::unexpected(v.error());
  }
  return {};
}

void show_setting(Ctx& c, const SettingSpec& s) {
  const std::string& value = c.dbg.settings().text(s.id);
  if (s.type == SettingType::String) {
    c.out.println("{} = \"{}\"", s.name, value);
  } else {
    c.out.println("{} = {}", s.name, value);
  }
}

Status cmd_show(Ctx& c) {
  if (c.args.empty()) {
    for (const SettingSpec& s : Settings::specs()) {
      show_setting(c, s);
    }
    return {};
  }
  std::string_view rest;
  auto spec = Settings::find(c.args, &rest);
  if (!spec) {
    return std::unexpected(spec.error());
  }
  show_setting(c, **spec);
  c.out.println("  {}.", (*spec)->summary);
  if (!(*spec)->choices.empty()) {
    c.out.println("  One of: {}.", (*spec)->choices);
  }
  return {};
}

Status cmd_alias(Ctx& c) {
  auto& aliases = c.shell.aliases();
  if (c.args.empty()) {
    for (const auto& [name, value] : aliases) {
      c.out.println("alias {} = {}", name, value);
    }
    if (aliases.empty()) {
      c.out.println("No aliases.  alias NAME = COMMAND defines one.");
    }
    return {};
  }
  std::string_view name;
  std::string_view value;
  if (size_t eq = c.args.find('='); eq != std::string_view::npos) {
    name = trim(c.args.substr(0, eq));
    value = trim(c.args.substr(eq + 1));
  } else {
    name = first_word(c.args, &value);
  }
  if (name.empty() || value.empty() ||
      name.find_first_of(" \t/") != std::string_view::npos) {
    return fail("Usage: alias NAME = COMMAND.");
  }
  std::string_view ignored;
  auto target = find_command(command_table(), first_word(value, &ignored),
                             "command");
  if (!target && !aliases.contains(first_word(value, &ignored))) {
    return std::unexpected(target.error());
  }
  aliases[std::string(name)] = std::string(value);
  return {};
}

Status cmd_unalias(Ctx& c) {
  auto& aliases = c.shell.aliases();
  auto found = aliases.find(c.args);
  if (found == aliases.end()) {
    return fail("No alias \"{}\".", c.args);
  }
  aliases.erase(found);
  return {};
}

Status cmd_define(Ctx& c) {
  std::string name(c.args);
  if (name.empty() || name.find_first_of(" \t/") != std::string::npos) {
    return fail("Usage: define NAME, then commands, then \"end\".");
  }
  if (c.from_tty) {
    c.out.println("Type commands for \"{}\", one per line.  End with a line "
                  "saying just \"end\".",
                  name);
  }
  auto block = c.shell.read_block();
  if (!block) {
    return std::unexpected(block.error());
  }
  c.shell.macros()[name] = std::move(*block);
  return {};
}

Status cmd_history(Ctx& c) {
  const History& h = c.shell.history();
  size_t count = h.size();
  if (!c.args.empty()) {
    auto n = parse_number(c.args, "A count");
    if (!n) {
      return std::unexpected(n.error());
    }
    count = std::min(count, static_cast<size_t>(*n));
  }
  for (size_t i = h.size() - count; i < h.size(); i++) {
    c.out.println("{:>5}  {}", h.first_number() + i, h.at(i));
    if (c.out.cut()) {
      break;
    }
  }
  return {};
}

Status cmd_echo(Ctx& c) {
  std::string text;
  for (size_t i = 0; i < c.args.size(); i++) {
    char ch = c.args[i];
    if (ch == '\\' && i + 1 < c.args.size()) {
      char e = c.args[++i];
      text.push_back(e == 'n' ? '\n' : e == 't' ? '\t' : e);
    } else {
      text.push_back(ch);
    }
  }
  if (text.empty() || text.back() != '\n') {
    text.push_back('\n');
  }
  c.out.write(text);
  return {};
}

Status cmd_quit(Ctx& c) {
  if (c.dbg.live() &&
      !c.shell.confirm(c.dbg.inferior().attached()
                           ? "A process is attached.  Detach and quit?"
                           : "The program is running.  Kill it and quit?",
                       c.from_tty)) {
    return fail("Not confirmed.");
  }
  int status = 0;
  if (!c.args.empty()) {
    auto n = parse_number(c.args, "An exit status");
    if (!n) {
      return std::unexpected(n.error());
    }
    status = *n;
  }
  c.shell.quit(status);
  return {};
}

void print_command_help(Ctx& c, const CommandSpec& spec,
                        std::string_view path) {
  c.out.println("{}", spec.usage.empty() ? path : spec.usage);
  c.out.println("  {}.", spec.summary);
  if (!spec.help.empty()) {
    c.out.println("{}", spec.help);
  }
  if (!spec.aliases.empty()) {
    c.out.println("  Also spelled: {}", spec.aliases);
  }
  if (!spec.subcommands.empty()) {
    c.out.println("  Subcommands:");
    for (const CommandSpec& sub : spec.subcommands) {
      c.out.println("    {} {:<14}{}", path, sub.name, sub.summary);
    }
  }
}

void print_key_help(Ctx& c) {
  c.out.println("Line editing keys (C- is Ctrl, M- is Alt or Esc first):");
  for (const KeyBinding& b : key_bindings()) {
    if (!b.keys.empty()) {
      c.out.println("  {:<16}{}", b.keys, b.what);
    }
  }
}

Status cmd_help(Ctx& c) {
  std::span<const CommandSpec> table = command_table();
  if (c.args.empty()) {
    for (int cat = 0; cat <= static_cast<int>(Category::Support); cat++) {
      Category category = static_cast<Category>(cat);
      c.out.println("{}:", category_title(category));
      for (const CommandSpec& spec : table) {
        if (spec.category == category) {
          c.out.println("  {:<12}{}", spec.name, spec.summary);
        }
      }
      c.out.println("");
    }
    c.out.println("\"help COMMAND\" says more about one command; \"help "
                  "editing\" lists the\nline editing keys.  A unique prefix "
                  "of a command is enough, and an empty\nline repeats a "
                  "stepping, listing or examining command.");
    return {};
  }
  if (c.args == "editing" || c.args == "keys") {
    print_key_help(c);
    return {};
  }
  std::string_view rest = c.args;
  std::string path;
  const CommandSpec* spec = nullptr;
  while (!rest.empty()) {
    std::string_view word = first_word(rest, &rest);
    auto found = find_command(
        table, word, path.empty() ? std::string("command") : path + " subcommand");
    if (!found) {
      return std::unexpected(found.error());
    }
    spec = *found;
    path += (path.empty() ? "" : " ") + std::string(spec->name);
    table = spec->subcommands;
    if (table.empty()) {
      break;
    }
  }
  print_command_help(c, *spec, path);
  return {};
}

void apropos_in(Ctx& c, std::span<const CommandSpec> table,
                const std::string& prefix, std::string_view needle,
                int* found) {
  auto contains = [&](std::string_view hay) {
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](char a, char b) {
                            auto lower = [](char x) {
                              return x >= 'A' && x <= 'Z'
                                         ? static_cast<char>(x - 'A' + 'a')
                                         : x;
                            };
                            return lower(a) == lower(b);
                          });
    return it != hay.end();
  };
  for (const CommandSpec& spec : table) {
    std::string path = prefix + std::string(spec.name);
    if (contains(spec.name) || contains(spec.summary) || contains(spec.help)) {
      c.out.println("{} -- {}", path, spec.summary);
      (*found)++;
    }
    apropos_in(c, spec.subcommands, path + " ", needle, found);
  }
}

Status cmd_apropos(Ctx& c) {
  if (c.args.empty()) {
    return fail("A word to search for is needed: apropos WORD.");
  }
  int found = 0;
  apropos_in(c, command_table(), "", c.args, &found);
  if (found == 0) {
    c.out.println("No command mentions \"{}\".", c.args);
  }
  return {};
}

// --- Tables ------------------------------------------------------------------

using enum Category;
using enum ArgKind;

constexpr CommandSpec kInfoCommands[] = {
    {"address", "", Data, "info address SYMBOL",
     "Say where a variable or function is stored", "", info_address,
     Expression, kNeedsProgram},
    {"args", "", Stack, "info args",
     "Show the arguments of the selected frame", "", info_args, None,
     kNeedsProcess},
    {"breakpoints", "b", Breakpoints, "info breakpoints",
     "List breakpoints with their conditions and hit counts", "",
     info_breakpoints},
    {"display", "", Data, "info display",
     "List the expressions shown at every stop", "", info_display},
    {"frame", "f", Stack, "info frame",
     "Describe the selected stack frame", "", info_frame, None,
     kNeedsProcess},
    {"functions", "", Data, "info functions [TEXT]",
     "List functions whose names contain TEXT", "", info_functions, None,
     kNeedsProgram},
    {"line", "", Data, "info line [LOCATION]",
     "Show the address of a source line", "", info_line, Location,
     kNeedsProgram},
    {"locals", "", Stack, "info locals",
     "Show the local variables of the selected frame", "", info_locals, None,
     kNeedsProcess},
    {"proc", "", Running, "info proc",
     "Show the process id, program file and memory map", "", info_proc, None,
     kNeedsProcess},
    {"program", "", Running, "info program",
     "Show the state of the program and why it stopped", "", info_program},
    {"registers", "r", Data, "info registers [REGISTER...]",
     "Show the registers of the thread that stopped", "", info_registers,
     Expression, kNeedsProcess},
    {"signals", "handle", Running, "info signals [SIGNAL]",
     "Show what the debugger does with each signal", "", info_signals,
     Signal},
    {"source", "", Files, "info source",
     "Name the current source file and the directories searched", "",
     info_source, None, kNeedsProgram},
    {"sources", "", Files, "info sources [TEXT]",
     "List the source files named in the debug information", "",
     info_sources, None, kNeedsProgram},
    {"symbol", "", Data, "info symbol ADDRESS",
     "Name the function or symbol at an address", "", info_symbol,
     Expression, kNeedsProgram},
    {"threads", "", Running, "info threads",
     "List the threads of the process", "", info_threads, None,
     kNeedsProcess},
    {"variables", "", Data, "info variables [TEXT]",
     "List global variables whose names contain TEXT", "", info_variables,
     None, kNeedsProgram},
};

constexpr CommandSpec kCommands[] = {
    // --- Running ---
    {"run", "r", Running, "run [ARGUMENTS]",
     "Start the program",
     "  ARGUMENTS replace those of the last run; without them the last ones\n"
     "  are used again (see \"show args\").  The program runs until a\n"
     "  breakpoint, a signal, or its exit.",
     cmd_run, File, kNeedsProgram},
    {"start", "", Running, "start [ARGUMENTS]",
     "Start the program and stop at the beginning of main", "", cmd_start,
     File, kNeedsProgram},
    {"continue", "c fg", Running, "continue [N]",
     "Resume the program",
     "  With N, the breakpoint stopped at is passed N-1 more times first.",
     cmd_continue, None, kNeedsProcess | kRepeat},
    {"step", "s", Running, "step [N]",
     "Run to the next source line, entering functions",
     "  A called function without line information is run through, not\n"
     "  entered (see \"show step-mode\").  N repeats the step.",
     cmd_step, None, kNeedsProcess | kRepeat},
    {"next", "n", Running, "next [N]",
     "Run to the next source line, stepping over calls", "", cmd_next, None,
     kNeedsProcess | kRepeat},
    {"stepi", "si", Running, "stepi [N]",
     "Execute one machine instruction", "", cmd_stepi, None,
     kNeedsProcess | kRepeat},
    {"nexti", "ni", Running, "nexti [N]",
     "Execute one machine instruction, stepping over calls", "", cmd_nexti,
     None, kNeedsProcess | kRepeat},
    {"finish", "", Running, "finish",
     "Run until the selected frame returns, and show the value returned", "",
     cmd_finish, None, kNeedsProcess},
    {"until", "u", Running, "until [LOCATION]",
     "Run to a later line, or to LOCATION",
     "  Without LOCATION: like \"next\", but a jump back to the top of a\n"
     "  loop does not stop.  With it: run until LOCATION is reached or the\n"
     "  selected frame returns.",
     cmd_until, Location, kNeedsProcess | kRepeat},
    {"advance", "", Running, "advance LOCATION",
     "Run until LOCATION is reached or the selected frame returns", "",
     cmd_advance, Location, kNeedsProcess},
    {"jump", "j", Running, "jump LOCATION",
     "Continue the program at a different place", "", cmd_jump, Location,
     kNeedsProcess},
    {"signal", "", Running, "signal SIGNAL",
     "Resume the program and give it a signal",
     "  \"signal 0\" resumes without the signal the program stopped at.",
     cmd_signal, Signal, kNeedsProcess},
    {"handle", "", Running,
     "handle SIGNAL [stop|nostop] [print|noprint] [pass|nopass]",
     "Choose what happens when the program gets a signal",
     "  stop    return to the prompt        nostop   keep running\n"
     "  print   announce the signal         noprint  say nothing\n"
     "  pass    let the program see it      nopass   discard it",
     cmd_handle, Signal},
    {"kill", "k", Running, "kill", "Kill the program being debugged", "",
     cmd_kill, None, kNeedsProcess},
    {"attach", "", Running, "attach PID",
     "Debug a process that is already running", "", cmd_attach},
    {"detach", "", Running, "detach",
     "Let the process go on running without the debugger", "", cmd_detach,
     None, kNeedsProcess},

    // --- Breakpoints ---
    {"break", "b br brea", Breakpoints, "break [LOCATION] [if CONDITION]",
     "Stop the program whenever it reaches a place",
     "  LOCATION is a FUNCTION, FILE:LINE, LINE, +N, -N or *ADDRESS; without\n"
     "  one, the current position.  A function name that names several\n"
     "  functions sets a breakpoint in each.  With \"if\", the program stops\n"
     "  only when CONDITION is true.",
     cmd_break, Location, kNeedsProgram},
    {"tbreak", "tb", Breakpoints, "tbreak [LOCATION] [if CONDITION]",
     "Set a breakpoint that is deleted the first time it is hit", "",
     cmd_tbreak, Location, kNeedsProgram},
    {"delete", "d", Breakpoints, "delete [N...]",
     "Delete breakpoints, or all of them", "", cmd_delete, BreakpointId},
    {"clear", "", Breakpoints, "clear [LOCATION]",
     "Delete the breakpoints at a place", "", cmd_clear, Location,
     kNeedsProgram},
    {"enable", "en", Breakpoints, "enable [N...]",
     "Enable breakpoints, or all of them", "", cmd_enable, BreakpointId},
    {"disable", "dis", Breakpoints, "disable [N...]",
     "Disable breakpoints, or all of them", "", cmd_disable, BreakpointId},
    {"condition", "", Breakpoints, "condition N [EXPRESSION]",
     "Make breakpoint N stop only when EXPRESSION is true",
     "  Without EXPRESSION the breakpoint stops every time again.",
     cmd_condition, BreakpointId},
    {"ignore", "", Breakpoints, "ignore N COUNT",
     "Pass breakpoint N the next COUNT times it is reached", "", cmd_ignore,
     BreakpointId},
    {"commands", "", Breakpoints, "commands [N]",
     "Give commands to run each time breakpoint N is hit",
     "  The commands follow, one per line, ended by \"end\".  Without N the\n"
     "  newest breakpoint is meant.  End them with \"continue\" to log and\n"
     "  go on.",
     cmd_commands, BreakpointId},

    // --- Stack ---
    {"backtrace", "bt where", Stack, "backtrace [N]",
     "Show the call stack, innermost frame first", "", cmd_backtrace, None,
     kNeedsProcess},
    {"frame", "f", Stack, "frame [N]",
     "Select frame N, or show the selected frame", "", cmd_frame, None,
     kNeedsProcess},
    {"up", "", Stack, "up [N]", "Select the frame that called this one", "",
     cmd_up, None, kNeedsProcess | kRepeat},
    {"down", "", Stack, "down [N]", "Select the frame this one called", "",
     cmd_down, None, kNeedsProcess | kRepeat},

    // --- Data ---
    {"print", "p inspect", Data, "print[/FORMAT] EXPRESSION",
     "Show the value of an expression",
     "  EXPRESSION may use variables, $registers ($x0, $sp, $pc), numbers,\n"
     "  the usual C operators, casts, a[i], s.m, p->m, &x, *p, sizeof, and\n"
     "  assignment.  $ is the last value printed and $N the Nth; $name is a\n"
     "  variable of your own.  FORMAT is one of:\n"
     "    x hex   d decimal   u unsigned   o octal   t binary\n"
     "    c character   a address   s string",
     cmd_print, Expression},
    {"x", "", Data, "x[/NFU] ADDRESS",
     "Examine memory",
     "  N is how many units, F a print format (see \"help print\"), and U\n"
     "  the unit: b byte, h 2 bytes, w 4 bytes, g 8 bytes.  The format and\n"
     "  unit stick, and a bare \"x\" continues where the last one ended.\n"
     "  Format i disassembles N instructions, one per line, and marks the\n"
     "  stopped pc with \"=>\": \"x/3i $pc\".",
     cmd_examine, Expression, kNeedsProcess | kRepeatBare},
    {"display", "", Data, "display[/FORMAT] EXPRESSION",
     "Show an expression every time the program stops", "", cmd_display,
     Expression},
    {"undisplay", "", Data, "undisplay [N...]",
     "Stop showing display expressions, or all of them", "", cmd_undisplay},
    {"whatis", "", Data, "whatis EXPRESSION",
     "Show the type of an expression", "", cmd_whatis, Expression,
     kNeedsProgram},
    {"ptype", "", Data, "ptype TYPE|EXPRESSION",
     "Show a type in full: the members of a struct, the names of an enum",
     "", cmd_ptype, Expression, kNeedsProgram},
    {"list", "l", Data, "list [LOCATION | FIRST,LAST]",
     "Show source lines",
     "  Without an argument, the lines after those last shown.",
     cmd_list, Location, kNeedsProgram | kRepeatBare},
    {"info", "i", Data, "info SUBCOMMAND",
     "Show things about the program being debugged", "", nullptr, None, 0,
     kInfoCommands},

    // --- Files ---
    {"file", "", Files, "file PROGRAM",
     "Choose the program to debug", "", cmd_file, File},
    {"directory", "dir", Files, "directory [DIR]",
     "Add a directory to search for source files", "", cmd_directory, File},
    {"cd", "", Files, "cd [DIR]", "Change the working directory", "", cmd_cd,
     File},
    {"pwd", "", Files, "pwd", "Show the working directory", "", cmd_pwd},
    {"source", "", Files, "source FILE", "Run the commands in a file", "",
     cmd_source, File},
    {"shell", "!", Files, "shell [COMMAND]",
     "Run a shell command, or a shell", "", cmd_shell, File},

    // --- Support ---
    {"help", "h ?", Support, "help [COMMAND]",
     "Describe the commands, or one of them", "", cmd_help, Command},
    {"apropos", "", Support, "apropos WORD",
     "Find the commands whose descriptions mention WORD", "", cmd_apropos},
    {"set", "", Support, "set SETTING VALUE | set var EXPRESSION",
     "Change a debugger setting, or assign to a variable",
     "  \"show\" lists the settings.  \"set var x = 3\" (or just \"set x = "
     "3\")\n  evaluates an assignment in the program.",
     cmd_set, Setting},
    {"show", "", Support, "show [SETTING]",
     "Show a debugger setting, or all of them", "", cmd_show, Setting},
    {"alias", "", Support, "alias [NAME = COMMAND]",
     "Give a command another name, or list the aliases",
     "  The alias may carry arguments: alias bm = break main.", cmd_alias,
     Command},
    {"unalias", "", Support, "unalias NAME", "Remove an alias", "",
     cmd_unalias},
    {"define", "", Support, "define NAME",
     "Define a command that runs a list of commands",
     "  The commands follow, one per line, ended by \"end\".", cmd_define},
    {"history", "", Support, "history [N]",
     "List the command history, or its last N lines", "", cmd_history},
    {"echo", "", Support, "echo TEXT", "Print TEXT", "", cmd_echo},
    {"quit", "q exit", Support, "quit [STATUS]", "Leave the debugger", "",
     cmd_quit},
};

}  // namespace

std::span<const CommandSpec> command_table() { return kCommands; }

}  // namespace davedb
