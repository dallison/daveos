// SPDX-License-Identifier: Apache-2.0

#include "debugger.h"

#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace davedb {

namespace {

// How many single steps one "step" or "next" may take before giving up.
constexpr int kMaxLineSteps = 200000;

struct InsnBytes {
  uint8_t raw[16] = {};
  uint32_t n = 0;
  std::span<const uint8_t> bytes() const { return {raw, n}; }
  explicit operator bool() const { return n != 0; }
};

InsnBytes read_insn(const Inferior& inf, uint64_t pc) {
  InsnBytes insn;
  uint32_t want = Isa::native().max_insn_bytes();
  if (want > sizeof insn.raw) {
    want = sizeof insn.raw;
  }
  if (inf.read(pc, std::span<uint8_t>(insn.raw, want))) {
    insn.n = want;
  }
  return insn;
}

bool all_digits(std::string_view s) {
  if (s.empty()) {
    return false;
  }
  for (char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}

int to_int(std::string_view s) {
  int n = 0;
  for (char c : s) {
    if (n > 100000000) {
      break;
    }
    n = n * 10 + (c - '0');
  }
  return n;
}

std::string_view trim(std::string_view s) {
  size_t a = s.find_first_not_of(" \t");
  if (a == std::string_view::npos) {
    return {};
  }
  return s.substr(a, s.find_last_not_of(" \t") - a + 1);
}

}  // namespace

Result<std::string> find_program(const std::string& name) {
  if (name.empty()) {
    return fail("no program name");
  }
  if (name.find('/') != std::string::npos) {
    if (access(name.c_str(), F_OK) != 0) {
      return fail_errno(name);
    }
    return name;
  }
  const char* env = getenv("PATH");
  std::string_view path = env != nullptr && env[0] != 0 ? env : "/bin:/sbin";
  while (!path.empty()) {
    size_t colon = path.find(':');
    std::string_view dir = path.substr(0, colon);
    path = colon == std::string_view::npos ? std::string_view()
                                           : path.substr(colon + 1);
    std::string candidate =
        std::format("{}/{}", dir.empty() ? "." : dir, name);
    if (access(candidate.c_str(), X_OK) == 0) {
      return candidate;
    }
  }
  return fail("{}: not found on PATH", name);
}

Debugger::Debugger(Settings& settings, Output& out)
    : settings_(settings), out_(out) {
  // Signals a program handles as a matter of course: pass them quietly.
  for (int quiet : {SIGALRM, SIGCHLD, SIGWINCH, SIGCONT, 23, 26, 27, 29}) {
    signals_[quiet] = SignalPolicy{false, false, true};
  }
  // These reach the debugger on the user's behalf, not the program's.
  for (int ours : {SIGTRAP, SIGINT, SIGSTOP}) {
    signals_[ours] = SignalPolicy{true, true, false};
  }
}

Status Debugger::require_live() const {
  if (!live()) {
    return fail("The program is not being run.");
  }
  return {};
}

void Debugger::invalidate() {
  frames_valid_ = false;
  frames_.clear();
  selected_ = 0;
}

Status Debugger::load_program(const std::string& path) {
  auto full = find_program(path);
  if (!full) {
    return std::unexpected(full.error());
  }
  auto image = Image::load(*full);
  if (!image) {
    return std::unexpected(image.error());
  }
  image_ = std::move(*image);
  program_ = *full;
  sources_.clear();
  missing_sources_.clear();
  list_file.clear();
  list_line = 0;
  if (!image_->warning().empty()) {
    out_.println("warning: {}: {}", program_, image_->warning());
  }
  return {};
}

void Debugger::after_launch() {
  invalidate();
  bias_ = 0;
  if (!has_program()) {
    return;
  }
  auto base = inferior_.text_base();
  if (base) {
    bias_ = *base - image_->load_vaddr();
  } else {
    out_.println("warning: {}", base.error().message);
  }
}

Status Debugger::run(const std::vector<std::string>& args, bool stop_at_main) {
  if (!has_program()) {
    return fail("No program to run. Use \"file PROGRAM\".");
  }
  if (live()) {
    return fail("The program is already being debugged.");
  }
  std::vector<std::string> argv{program_};
  argv.insert(argv.end(), args.begin(), args.end());
  std::string shown = program_;
  for (const std::string& a : args) {
    shown += " " + a;
  }
  out_.println("Starting program: {}", shown);
  if (auto ok = inferior_.launch(argv); !ok) {
    return ok;
  }
  after_launch();
  if (stop_at_main) {
    auto entry = image_->address_of("main");
    if (!entry) {
      out_.println("No \"main\" in {}; stopped at the first instruction.",
                   program_);
      Stop here;
      here.event = inferior_.stop();
      here.why = Why::Stepped;
      report(here);
      return {};
    }
    breakpoints_.add(image_->after_prologue(*entry), "main", true);
  }
  return resume();
}

Status Debugger::attach(pid_t pid) {
  if (auto ok = inferior_.attach(pid); !ok) {
    return ok;
  }
  std::string exe = inferior_.exe_path();
  if (!exe.empty() && exe != program_) {
    if (auto ok = load_program(exe); !ok) {
      out_.println("warning: {}", ok.error().message);
    }
  }
  after_launch();
  out_.println("Attached to process {}", pid);
  Stop here;
  here.event = inferior_.stop();
  here.why = Why::Stepped;
  report(here);
  return {};
}

Status Debugger::detach() {
  if (auto ok = require_live(); !ok) {
    return ok;
  }
  pid_t pid = inferior_.pid();
  auto ok = inferior_.detach(std::exchange(pending_signal_, 0));
  invalidate();
  breakpoints_.remove_internal();
  if (ok) {
    out_.println("Detached from process {}", pid);
  }
  return ok;
}

Status Debugger::kill() {
  if (auto ok = require_live(); !ok) {
    return ok;
  }
  pending_signal_ = 0;
  auto ok = inferior_.kill();
  invalidate();
  breakpoints_.remove_internal();
  return ok;
}

bool Debugger::breakpoint_qualifies(Breakpoint& b) {
  if (b.internal()) {
    const Isa& isa = Isa::native();
    return b.frame == 0 ||
           isa.read_register(inferior_.regs(), isa.frame_pointer()) == b.frame;
  }
  if (!b.condition.empty()) {
    Evaluator eval(*this);
    auto v = eval.evaluate(b.condition);
    if (!v) {
      // Stopping is the safe reading of a condition that cannot be read.
      out_.println("Error in the condition of breakpoint {}: {}", b.id,
                   v.error().message);
    } else if (v->bits == 0) {
      return false;
    }
  }
  b.hits++;
  if (b.ignore > 0) {
    b.ignore--;
    return false;
  }
  return true;
}

void Debugger::handle_exec() {
  std::string exe = inferior_.exe_path();
  if (!exe.empty()) {
    if (auto ok = load_program(exe); !ok) {
      out_.println("warning: {}", ok.error().message);
    }
  }
  after_launch();
  // The old addresses mean nothing in the new program: place each
  // breakpoint again from what the user typed.
  for (Breakpoint& b : breakpoints_.all()) {
    if (b.internal()) {
      continue;
    }
    auto where = resolve_location(b.spec);
    if (where && !where->empty()) {
      b.addr = where->front();
    } else {
      b.enabled = false;
      out_.println("Breakpoint {} disabled: \"{}\" is not in {}", b.id, b.spec,
                   program_);
    }
  }
}

Result<Debugger::Stop> Debugger::go(Mode mode) {
  if (auto ok = require_live(); !ok) {
    return std::unexpected(ok.error());
  }
  clear_interrupt();
  int sig = std::exchange(pending_signal_, 0);
  for (;;) {
    invalidate();
    // A breakpoint under the pc must not be inserted, or the program would
    // hit it without moving: step off it first, with nothing inserted.
    bool stepping = mode == Mode::Step ||
                    breakpoints_.any_enabled_at(to_file(inferior_.pc()));
    bool inserted = false;
    Result<StopEvent> ev = StopEvent{};
    if (stepping) {
      ev = inferior_.step(sig);
      sig = 0;
      if (ev && mode == Mode::Continue && ev->kind == StopKind::Signal &&
          ev->signal == SIGTRAP) {
        stepping = false;
      }
    }
    if (!stepping) {
      if (auto ok = breakpoints_.insert_all(inferior_, bias_); !ok) {
        breakpoints_.remove_all(inferior_, bias_);
        return std::unexpected(ok.error());
      }
      inserted = true;
      ev = inferior_.resume(sig);
      sig = 0;
    }
    std::vector<CodePatch> patches = breakpoints_.patches(bias_);
    breakpoints_.remove_all(inferior_, bias_);
    if (!ev) {
      return std::unexpected(ev.error());
    }

    Stop stop;
    stop.event = *ev;
    if (!ev->alive()) {
      stop.why = Why::Gone;
      return stop;
    }
    if (ev->kind == StopKind::Event) {
      if (ev->event == PTRACE_EVENT_FORK || ev->event == PTRACE_EVENT_VFORK) {
        // The child is a copy, breakpoint instructions included. It is
        // not being debugged, so it gets its own code back and goes free.
        pid_t child = static_cast<pid_t>(ev->message);
        auto ok = Inferior::release_child(child, patches);
        if (!ok) {
          out_.println("warning: forked process {}: {}", child,
                       ok.error().message);
        }
        continue;
      }
      if (ev->event == PTRACE_EVENT_EXEC) {
        handle_exec();
        stop.why = Why::Exec;
        return stop;
      }
      continue;  // a new thread: nothing to do
    }

    if (ev->signal == SIGTRAP) {
      if (inserted) {
        uint64_t pc = to_file(inferior_.pc());
        bool ours = false;
        for (Breakpoint& b : breakpoints_.all()) {
          if (!b.enabled || b.addr != pc) {
            continue;
          }
          ours = true;
          if (!breakpoint_qualifies(b)) {
            continue;
          }
          if (b.internal()) {
            stop.internal = true;
          } else {
            stop.hit.push_back(b.id);
          }
        }
        if (ours) {
          if (stop.internal || !stop.hit.empty()) {
            stop.why = Why::Breakpoint;
            return stop;
          }
          continue;  // condition false, hit ignored, or another frame
        }
        // Not ours: a trap in the program itself, reported as a signal.
      } else if (stepping) {
        stop.why = Why::Stepped;
        return stop;
      }
    }

    int number = ev->signal > 0 && ev->signal < kSignalCount ? ev->signal : 0;
    SignalPolicy policy = signals_[number];
    if (!policy.stop) {
      if (policy.print) {
        out_.println("\nProgram received signal {}, {}.",
                     signal_name(ev->signal), signal_description(ev->signal));
      }
      sig = policy.pass ? ev->signal : 0;
      continue;
    }
    pending_signal_ = policy.pass ? ev->signal : 0;
    stop.why = Why::Signal;
    return stop;
  }
}

Result<Debugger::Stop> Debugger::run_to(uint64_t file_addr, uint64_t frame) {
  breakpoints_.add_internal(file_addr, frame);
  auto stop = go(Mode::Continue);
  breakpoints_.remove_internal();
  return stop;
}

Result<Debugger::Stop> Debugger::step_over_call() {
  const Isa& isa = Isa::native();
  uint64_t pc = inferior_.pc();
  InsnBytes insn = read_insn(inferior_, pc);
  uint64_t ret = insn ? isa.call_return(pc, insn.bytes()) : 0;
  if (ret != 0) {
    return run_to(to_file(ret),
                  isa.read_register(inferior_.regs(), isa.frame_pointer()));
  }
  return go(Mode::Step);
}

namespace {

// A step that ended where it meant to, as opposed to at a breakpoint, a
// signal or the end of the program.
bool plain_step(bool stepped, bool internal_only) {
  return stepped || internal_only;
}

}  // namespace

Result<Debugger::Stop> Debugger::step_one_line(bool over_calls) {
  if (!has_program()) {
    return over_calls ? step_over_call() : go(Mode::Step);
  }
  const Image& img = *image_;
  uint64_t start = to_file(inferior_.pc());
  const LineEntry* row = img.line_at(start);
  if (row == nullptr) {
    // No lines here, so an instruction is the only unit there is.
    return over_calls ? step_over_call() : go(Mode::Step);
  }
  int line = row->line;
  uint32_t file = row->file;
  uint64_t fn = img.function_start(start);
  bool skip_unknown = settings_.text(SettingId::StepMode) == "skip";
  const Isa& isa = Isa::native();

  Result<Stop> s = Stop{};
  for (int guard = 0; guard < kMaxLineSteps; guard++) {
    uint64_t cur = inferior_.pc();
    uint64_t fp = isa.read_register(inferior_.regs(), isa.frame_pointer());
    InsnBytes insn = read_insn(inferior_, cur);
    uint64_t ret = insn ? isa.call_return(cur, insn.bytes()) : 0;
    bool call = ret != 0;
    s = call && over_calls ? run_to(to_file(ret), fp) : go(Mode::Step);
    if (!s) {
      return s;
    }
    auto plain = [](const Stop& st) {
      return plain_step(st.why == Why::Stepped,
                        st.why == Why::Breakpoint && st.hit.empty());
    };
    if (!plain(*s)) {
      return s;
    }
    uint64_t now = to_file(inferior_.pc());
    uint64_t now_fn = img.function_start(now);
    const LineEntry* r = img.line_at(now);

    if (call && !over_calls && now_fn != fn) {
      if (r != nullptr) {
        // Into a function with lines: stop at its first one.
        uint64_t body = img.after_prologue(now_fn != 0 ? now_fn : now);
        if (body != now) {
          s = run_to(body, 0);
        }
        return s;
      }
      if (!skip_unknown) {
        return s;
      }
      // A library routine or the dynamic linker: let it run and carry on
      // from where the call returns.
      s = run_to(to_file(ret), fp);
      if (!s || !plain(*s)) {
        return s;
      }
      continue;
    }
    if (r == nullptr) {
      return s;  // left the code that has line numbers
    }
    bool new_line = now_fn != fn || r->line != line || r->file != file;
    if (!new_line) {
      continue;
    }
    if (r->addr == now) {
      return s;
    }
    // In the middle of another line, as after a return: finish that line
    // rather than stop part way through a statement.
    fn = now_fn;
    line = r->line;
    file = r->file;
  }
  return s;
}

Status Debugger::resume() {
  auto s = go(Mode::Continue);
  if (!s) {
    return std::unexpected(s.error());
  }
  report(*s);
  return {};
}

Status Debugger::step_instruction(bool over_calls, int count) {
  if (auto ok = require_live(); !ok) {
    return ok;
  }
  Stop last;
  for (int i = 0; i < std::max(count, 1); i++) {
    auto s = over_calls ? step_over_call() : go(Mode::Step);
    if (!s) {
      return std::unexpected(s.error());
    }
    last = *s;
    bool plain = last.why == Why::Stepped ||
                 (last.why == Why::Breakpoint && last.hit.empty());
    if (!plain) {
      break;
    }
  }
  // An instruction step always shows where it is: pass a function that
  // matches nothing.
  report(last, ~0ull);
  return {};
}

Status Debugger::step_line(bool over_calls, int count) {
  if (auto ok = require_live(); !ok) {
    return ok;
  }
  uint64_t from = has_program()
                      ? image_->function_start(to_file(inferior_.pc()))
                      : 0;
  Stop last;
  for (int i = 0; i < std::max(count, 1); i++) {
    auto s = step_one_line(over_calls);
    if (!s) {
      return std::unexpected(s.error());
    }
    last = *s;
    bool plain = last.why == Why::Stepped ||
                 (last.why == Why::Breakpoint && last.hit.empty());
    if (!plain) {
      break;
    }
  }
  report(last, from == 0 ? ~0ull : from);
  return {};
}

Status Debugger::finish() {
  auto all = frames();
  if (!all) {
    return std::unexpected(all.error());
  }
  size_t level = static_cast<size_t>(selected_);
  if (level + 1 >= all->size()) {
    return fail("\"finish\" needs a caller, and this is the outermost frame.");
  }
  Frame callee = (*all)[level];
  Frame caller = (*all)[level + 1];
  out_.println("Run till exit from #{}  {}", callee.level,
               describe(callee.lookup_pc(), true));
  auto s = run_to(to_file(caller.pc), caller.fp);
  if (!s) {
    return std::unexpected(s.error());
  }
  report(*s, ~0ull);
  if (s->why == Why::Breakpoint && s->internal) {
    const Isa& isa = Isa::native();
    uint64_t rv = isa.read_register(inferior_.regs(), isa.return_value());
    out_.println("Value returned in {}: {} ({:#x})", isa.return_value_name(),
                 static_cast<int64_t>(rv), rv);
  }
  return {};
}

Status Debugger::until(std::optional<uint64_t> file_addr) {
  if (auto ok = require_live(); !ok) {
    return ok;
  }
  uint64_t start = to_file(inferior_.pc());
  uint64_t fn = has_program() ? image_->function_start(start) : 0;
  if (!file_addr) {
    // "next", except that a jump back to an earlier line (the bottom of a
    // loop) does not count as arriving.
    Stop last;
    for (int guard = 0; guard < kMaxLineSteps; guard++) {
      auto s = step_one_line(true);
      if (!s) {
        return std::unexpected(s.error());
      }
      last = *s;
      bool plain = last.why == Why::Stepped ||
                   (last.why == Why::Breakpoint && last.hit.empty());
      if (!plain) {
        break;
      }
      uint64_t now = to_file(inferior_.pc());
      if (!has_program() || image_->function_start(now) != fn || now > start) {
        break;
      }
    }
    report(last, fn == 0 ? ~0ull : fn);
    return {};
  }
  auto all = frames();
  if (!all) {
    return std::unexpected(all.error());
  }
  size_t level = static_cast<size_t>(selected_);
  breakpoints_.add_internal(*file_addr, 0);
  if (level + 1 < all->size()) {
    const Frame& caller = (*all)[level + 1];
    breakpoints_.add_internal(to_file(caller.pc), caller.fp);
  }
  auto s = go(Mode::Continue);
  breakpoints_.remove_internal();
  if (!s) {
    return std::unexpected(s.error());
  }
  report(*s, ~0ull);
  return {};
}

Status Debugger::jump(uint64_t file_addr) {
  if (auto ok = require_live(); !ok) {
    return ok;
  }
  Registers regs = inferior_.regs();
  regs.pc = to_process(file_addr);
  if (auto ok = inferior_.set_regs(regs); !ok) {
    return ok;
  }
  out_.println("Continuing at {:#x}.", regs.pc);
  return resume();
}

void Debugger::report(const Stop& stop, uint64_t from_function) {
  invalidate();
  const StopEvent& ev = stop.event;
  if (stop.why == Why::Gone) {
    breakpoints_.remove_internal();
    pending_signal_ = 0;
    if (ev.kind == StopKind::Killed) {
      out_.println("\nProgram terminated with signal {}, {}.",
                   signal_name(ev.signal), signal_description(ev.signal));
    } else if (ev.exit_code == 0) {
      out_.println("[Program exited normally]");
    } else {
      out_.println("[Program exited with code {}]", ev.exit_code);
    }
    return;
  }

  uint64_t pc = inferior_.pc();
  bool show_frame = true;
  switch (stop.why) {
    case Why::Exec:
      out_.println("Program is now running {}", program_);
      break;
    case Why::Signal:
      out_.println("\nProgram received signal {}, {}.", signal_name(ev.signal),
                   signal_description(ev.signal));
      break;
    case Why::Breakpoint:
      if (!stop.hit.empty()) {
        const Breakpoint* b = breakpoints_.find(stop.hit.front());
        out_.print("\n{} {}, ",
                   b != nullptr && b->temporary ? "Temporary breakpoint"
                                                : "Breakpoint",
                   stop.hit.front());
        break;
      }
      [[fallthrough]];
    case Why::Stepped:
      // Within one function the source line says enough.
      show_frame = !has_program() || from_function == ~0ull ||
                   image_->function_start(to_file(pc)) != from_function ||
                   image_->line_at(to_file(pc)) == nullptr;
      break;
    case Why::Gone:
      break;
  }
  if (show_frame) {
    out_.println("{}", describe(pc));
  }
  print_source_line(pc);

  for (int id : stop.hit) {
    Breakpoint* b = breakpoints_.find(id);
    if (b == nullptr) {
      continue;
    }
    stop_commands_.insert(stop_commands_.end(), b->commands.begin(),
                          b->commands.end());
    if (b->temporary) {
      breakpoints_.remove(id);
    }
  }
  show_displays();
}

void Debugger::print_source_line(uint64_t process_addr) {
  if (!has_program()) {
    return;
  }
  const LineEntry* row = image_->line_at(to_file(process_addr));
  if (row == nullptr) {
    return;
  }
  const std::string& file = image_->file_name(row->file);
  list_file = file;
  list_line = std::max(1, row->line - settings_.number(SettingId::ListSize) / 2);
  auto lines = source(file);
  if (lines && row->line >= 1 &&
      static_cast<size_t>(row->line) <= lines->size()) {
    out_.println("{}\t{}", row->line,
                 (*lines)[static_cast<size_t>(row->line) - 1]);
    return;
  }
  // No text to show, but the line still says where a step ended. Why there
  // is no text is said once per file.
  if (!missing_sources_[file]) {
    missing_sources_[file] = true;
    out_.println("{}\tin {} (no source file; \"directory DIR\" adds a place "
                 "to look)",
                 row->line, file);
  } else {
    out_.println("{}\tin {}", row->line, file);
  }
}

std::string Debugger::symbolize(uint64_t process_addr) const {
  if (has_program()) {
    uint64_t fa = to_file(process_addr);
    uint64_t start = image_->function_start(fa);
    std::string name = image_->name_at(fa);
    if (!name.empty() && start != 0) {
      return fa == start ? name : std::format("{}+{}", name, fa - start);
    }
  }
  return std::format("{:#x}", process_addr);
}

std::string Debugger::describe(uint64_t process_addr, bool always_address) {
  if (!has_program()) {
    return std::format("{:#018x} in ?? ()", process_addr);
  }
  uint64_t fa = to_file(process_addr);
  std::string name = image_->name_at(fa);
  const LineEntry* row = image_->line_at(fa);
  std::string s;
  if (always_address || row == nullptr || row->addr != fa) {
    s = std::format("{:#018x} in ", process_addr);
  }
  s += name.empty() ? "??" : name;
  s += " ()";
  if (row != nullptr) {
    s += std::format(" at {}:{}", base_name(image_->file_name(row->file)),
                     row->line);
  }
  return s;
}

// True while the function at the pc has not pushed its frame record yet
// (or has popped it already), so the caller is still described by the
// link register, or by the return address at [sp], rather than by the
// record the frame pointer points to.
bool Debugger::frame_record_pending(const Registers& regs) const {
  if (!has_program()) {
    return false;
  }
  uint64_t start = image_->function_start(to_file(regs.pc));
  if (start == 0) {
    return false;
  }
  const Isa& isa = Isa::native();
  InsnBytes here = read_insn(inferior_, regs.pc);
  if (here && isa.is_return(here.bytes())) {
    return true;
  }
  uint64_t from = to_process(start);
  if (regs.pc < from || regs.pc - from > 64) {
    return false;
  }
  for (uint64_t at = from; at < regs.pc;) {
    InsnBytes insn = read_insn(inferior_, at);
    if (!insn) {
      return false;
    }
    if (isa.establishes_frame(insn.bytes())) {
      return false;
    }
    uint32_t n = isa.insn_size(insn.bytes());
    if (n == 0) {
      return false;
    }
    at += n;
  }
  return true;
}

Result<std::span<const Frame>> Debugger::frames() {
  if (auto ok = require_live(); !ok) {
    return std::unexpected(ok.error());
  }
  if (frames_valid_) {
    return std::span<const Frame>(frames_);
  }
  const Registers& regs = inferior_.regs();
  const Isa& isa = Isa::native();
  size_t limit =
      static_cast<size_t>(settings_.number(SettingId::BacktraceLimit));
  frames_.clear();
  uint64_t fp = isa.read_register(regs, isa.frame_pointer());
  frames_.push_back(Frame{0, regs.pc, fp, regs.sp});
  if (frame_record_pending(regs)) {
    uint64_t ret = 0;
    int lr = isa.link_register();
    if (lr >= 0) {
      ret = isa.read_register(regs, lr);
    } else {
      auto slot = inferior_.read_value<uint64_t>(
          regs.sp + static_cast<uint64_t>(isa.return_address_sp_offset()));
      if (slot) {
        ret = *slot;
      }
    }
    if (ret != 0) {
      frames_.push_back(Frame{1, ret, fp, 0});
    }
  }
  while (frames_.size() < limit) {
    if (fp == 0 || (fp & 7) != 0) {
      break;
    }
    auto next_fp = inferior_.read_value<uint64_t>(fp);
    auto ret = inferior_.read_value<uint64_t>(fp + 8);
    if (!next_fp || !ret || *ret == 0) {
      break;
    }
    frames_.push_back(
        Frame{static_cast<int>(frames_.size()), *ret, *next_fp, 0});
    // Callers sit higher on the stack. Anything else is not a frame chain.
    if (*next_fp <= fp) {
      break;
    }
    fp = *next_fp;
  }
  frames_valid_ = true;
  return std::span<const Frame>(frames_);
}

Result<Frame> Debugger::selected_frame() {
  auto all = frames();
  if (!all) {
    return std::unexpected(all.error());
  }
  size_t level = static_cast<size_t>(selected_);
  return (*all)[level < all->size() ? level : 0];
}

Status Debugger::select_frame(int level) {
  auto all = frames();
  if (!all) {
    return std::unexpected(all.error());
  }
  if (level < 0) {
    return fail("Bottom (innermost) frame selected; you can't go down.");
  }
  if (static_cast<size_t>(level) >= all->size()) {
    return fail("No frame {}; the outermost is {}.", level, all->size() - 1);
  }
  selected_ = level;
  return {};
}

void Debugger::print_frame(const Frame& frame, bool with_source) {
  std::string where = frame.level == 0 ? describe(frame.pc)
                                       : describe(frame.lookup_pc(), true);
  if (frame.level != 0) {
    // Show the return address itself, not the lookup address before it.
    where.replace(0, 18, std::format("{:#018x}", frame.pc));
  }
  out_.println("#{:<2} {}", frame.level, where);
  if (with_source) {
    print_source_line(frame.lookup_pc());
  }
}

Result<Value> Debugger::variable_value(const Variable& var,
                                       const Frame& frame) {
  Evaluator eval(*this);
  switch (var.kind) {
    case LocKind::FrameBase:
      // DaveCC's frame base is the frame pointer (x29 on aarch64).
      return eval.load(frame.fp + static_cast<uint64_t>(var.offset), var.type,
                       0);
    case LocKind::Address:
      return eval.load(to_process(static_cast<uint64_t>(var.offset)), var.type,
                       0);
    case LocKind::RegOffset: {
      const Isa& isa = Isa::native();
      if (var.reg == isa.frame_pointer()) {
        return eval.load(frame.fp + static_cast<uint64_t>(var.offset),
                         var.type, 0);
      }
      if (frame.level != 0) {
        break;
      }
      if (var.reg == isa.stack_pointer()) {
        return eval.load(frame.sp + static_cast<uint64_t>(var.offset),
                         var.type, 0);
      }
      return eval.load(isa.read_register(inferior_.regs(), var.reg) +
                           static_cast<uint64_t>(var.offset),
                       var.type, 0);
    }
    case LocKind::Reg: {
      if (frame.level != 0) {
        break;
      }
      Value v;
      v.type = var.type;
      v.place = Value::Place::Register;
      v.reg = var.reg;
      const Isa& isa = Isa::native();
      uint64_t raw = var.reg >= 0 && var.reg < 31
                         ? isa.read_register(inferior_.regs(), var.reg)
                         : inferior_.regs().sp;
      uint32_t size = image_->type_size(var.type);
      if (size != 0 && size < 8) {
        raw &= (1ull << (size * 8)) - 1;
        const Type* t = image_->type(image_->strip_type(var.type));
        if (t != nullptr && t->kind == TypeKind::Signed &&
            (raw >> (size * 8 - 1)) != 0) {
          raw |= ~0ull << (size * 8);
        }
      }
      v.bits = raw;
      return v;
    }
    case LocKind::None:
      return fail("\"{}\" has no location here (optimized out)", var.name);
  }
  return fail("\"{}\" is in a register that frame {} no longer holds",
              var.name, frame.level);
}

Result<std::span<const std::string>> Debugger::source(const std::string& file) {
  auto cached = sources_.find(file);
  if (cached != sources_.end()) {
    return std::span<const std::string>(cached->second);
  }
  std::vector<std::string> candidates{file};
  for (const std::string& dir : dirs_) {
    if (!file.empty() && file[0] != '/') {
      candidates.push_back(dir + "/" + file);
    }
    candidates.push_back(dir + "/" + std::string(base_name(file)));
  }
  for (const std::string& path : candidates) {
    FILE* f = fopen(path.c_str(), "r");
    if (f == nullptr) {
      continue;
    }
    std::vector<std::string> lines;
    std::string line;
    int c;
    while ((c = fgetc(f)) != EOF) {
      if (c == '\n') {
        lines.push_back(std::move(line));
        line.clear();
      } else if (c != '\r') {
        line.push_back(static_cast<char>(c));
      }
    }
    if (!line.empty()) {
      lines.push_back(std::move(line));
    }
    fclose(f);
    auto added = sources_.emplace(file, std::move(lines));
    return std::span<const std::string>(added.first->second);
  }
  return fail("{}: no such source file", file);
}

void Debugger::add_source_directory(std::string dir) {
  while (dir.size() > 1 && dir.back() == '/') {
    dir.pop_back();
  }
  if (std::find(dirs_.begin(), dirs_.end(), dir) == dirs_.end()) {
    dirs_.insert(dirs_.begin(), std::move(dir));
  }
  // A file that was missing may be findable now.
  missing_sources_.clear();
}

Status Debugger::list_lines(const std::string& file, int first, int last,
                            int mark) {
  auto lines = source(file);
  if (!lines) {
    return std::unexpected(lines.error());
  }
  int total = static_cast<int>(lines->size());
  first = std::max(first, 1);
  if (first > total) {
    return fail("Line {} is past the end of {} ({} lines).", first,
                base_name(file), total);
  }
  last = std::min(last, total);
  for (int n = first; n <= last; n++) {
    out_.println("{}{}\t{}", n == mark ? ">" : "", n,
                 (*lines)[static_cast<size_t>(n) - 1]);
  }
  list_file = file;
  list_line = last + 1;
  return {};
}

void Debugger::reset_list_position() {
  if (!has_program()) {
    return;
  }
  const LineEntry* row = nullptr;
  if (live()) {
    if (auto frame = selected_frame()) {
      row = image_->line_at(to_file(frame->lookup_pc()));
    }
  }
  if (row == nullptr) {
    if (auto entry = image_->address_of("main")) {
      row = image_->line_at(image_->after_prologue(*entry));
    }
  }
  if (row != nullptr) {
    list_file = image_->file_name(row->file);
    list_line =
        std::max(1, row->line - settings_.number(SettingId::ListSize) / 2);
  }
}

Result<std::vector<uint64_t>> Debugger::resolve_location(
    std::string_view spec) {
  spec = trim(spec);
  if (!has_program()) {
    return fail("No program loaded. Use \"file PROGRAM\".");
  }
  const Image& img = *image_;

  if (spec.empty()) {
    auto frame = selected_frame();
    if (!frame) {
      return std::unexpected(frame.error());
    }
    return std::vector<uint64_t>{to_file(frame->pc)};
  }

  if (spec[0] == '*') {
    Evaluator eval(*this);
    auto v = eval.evaluate(spec.substr(1));
    if (!v) {
      return std::unexpected(v.error());
    }
    // An address typed before the program runs can only be a file address.
    return std::vector<uint64_t>{live() ? to_file(v->bits) : v->bits};
  }

  // The file a bare line number refers to.
  auto default_file = [&]() -> std::string {
    if (live()) {
      if (auto frame = selected_frame()) {
        if (const LineEntry* row = img.line_at(to_file(frame->lookup_pc()))) {
          return img.file_name(row->file);
        }
      }
    }
    if (list_file.empty()) {
      reset_list_position();
    }
    return list_file;
  };

  auto by_line = [&](std::string_view file,
                     int line) -> Result<std::vector<uint64_t>> {
    // A line with no code of its own stands for the next one that has.
    for (int n = line; n < line + 8; n++) {
      std::vector<uint64_t> found = img.addresses_for_line(file, n);
      if (!found.empty()) {
        return found;
      }
    }
    return fail("No code at line {} of {}.", line,
                file.empty() ? "the program" : base_name(file));
  };

  if (all_digits(spec)) {
    return by_line(default_file(), to_int(spec));
  }
  if ((spec[0] == '+' || spec[0] == '-') && all_digits(spec.substr(1))) {
    auto frame = selected_frame();
    if (!frame) {
      return std::unexpected(frame.error());
    }
    const LineEntry* row = img.line_at(to_file(frame->lookup_pc()));
    if (row == nullptr) {
      return fail("No line number information for the current location.");
    }
    int delta = to_int(spec.substr(1));
    return by_line(img.file_name(row->file),
                   spec[0] == '+' ? row->line + delta : row->line - delta);
  }
  size_t colon = spec.rfind(':');
  if (colon != std::string_view::npos && colon > 0 && spec[colon - 1] != ':' &&
      all_digits(spec.substr(colon + 1))) {
    return by_line(trim(spec.substr(0, colon)), to_int(spec.substr(colon + 1)));
  }

  // A function. The symbol table has qualified names ("ns::f"); the debug
  // information has every function by its plain name.
  std::vector<uint64_t> found;
  auto add = [&](uint64_t entry) {
    uint64_t at = img.after_prologue(entry);
    if (std::find(found.begin(), found.end(), at) == found.end()) {
      found.push_back(at);
    }
  };
  for (const Symbol& s : img.symbols()) {
    if (s.func && (s.name == spec || s.linkage == spec)) {
      add(s.value);
    }
  }
  if (found.empty()) {
    for (const Function& f : img.functions()) {
      if (f.name == spec) {
        add(f.lo);
      }
    }
  }
  if (found.empty()) {
    return fail("Function \"{}\" is not defined in {}.", spec,
                base_name(program_));
  }
  return found;
}

int Debugger::add_display(std::string expression, char format) {
  Display d;
  d.id = next_display_++;
  d.expression = std::move(expression);
  d.format = format;
  displays_.push_back(std::move(d));
  return displays_.back().id;
}

void Debugger::show_displays() {
  if (!live()) {
    return;
  }
  for (const Display& d : displays_) {
    Evaluator eval(*this);
    auto v = eval.evaluate(d.expression);
    if (v) {
      out_.println("{}: {} = {}", d.id, d.expression,
                   eval.format(*v, d.format));
    } else {
      out_.println("{}: {} = <{}>", d.id, d.expression, v.error().message);
    }
  }
}

std::vector<std::string> Debugger::take_stop_commands() {
  return std::exchange(stop_commands_, {});
}

}  // namespace davedb
