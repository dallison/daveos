// SPDX-License-Identifier: Apache-2.0
// The debugging session: one program image, at most one process, its
// breakpoints, frames and signal policy. The command layer drives this;
// nothing here parses command lines.

#pragma once

#include "arch/isa.h"
#include "breakpoint.h"
#include "expr.h"
#include "image.h"
#include "result.h"
#include "settings.h"
#include "target.h"
#include "terminal.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

struct Frame {
  int level = 0;
  uint64_t pc = 0;  // process address; a return address when level > 0
  uint64_t fp = 0;  // frame pointer while this frame runs
  uint64_t sp = 0;  // known for level 0 only

  // Address to look up for symbols and lines: a return address belongs to
  // the call before it.
  uint64_t lookup_pc() const {
    return level == 0 ? pc : Isa::native().call_site(pc);
  }
};

struct SignalPolicy {
  bool stop = true;   // return to the prompt
  bool print = true;  // say the signal arrived
  bool pass = true;   // give it to the program when it resumes
};

struct Display {
  int id = 0;
  std::string expression;
  char format = 0;
};

class Debugger {
 public:
  Debugger(Settings& settings, Output& out);

  // --- Program -----------------------------------------------------------
  // |path| may be a bare name found on PATH.
  Status load_program(const std::string& path);
  bool has_program() const { return image_.has_value(); }
  const Image& image() const { return *image_; }
  const std::string& program_path() const { return program_; }

  // --- Process -----------------------------------------------------------
  // Starts the program and runs to the first stop; with |stop_at_main| a
  // temporary breakpoint at main ends the run there.
  Status run(const std::vector<std::string>& args, bool stop_at_main);
  Status attach(pid_t pid);
  Status detach();
  Status kill();
  bool live() const { return inferior_.live(); }
  Inferior& inferior() { return inferior_; }
  const Inferior& inferior() const { return inferior_; }

  // --- Run control: each returns once the next stop has been reported ----
  Status resume();
  Status step_instruction(bool over_calls, int count);
  Status step_line(bool over_calls, int count);
  Status finish();
  // Runs until |file_addr| is reached in the selected frame, or the frame
  // returns. Without an address: to a line after the current one.
  Status until(std::optional<uint64_t> file_addr);
  Status jump(uint64_t file_addr);
  // Signal delivered when the program next resumes. 0: none.
  void set_pending_signal(int sig) { pending_signal_ = sig; }
  int pending_signal() const { return pending_signal_; }

  // --- Addresses ---------------------------------------------------------
  uint64_t bias() const { return bias_; }
  uint64_t to_file(uint64_t process_addr) const { return process_addr - bias_; }
  uint64_t to_process(uint64_t file_addr) const { return file_addr + bias_; }

  // "break", "list", "until" and "jump" locations: *EXPR, FUNCTION,
  // FILE:LINE, LINE, +N, -N. A function or line can be several places.
  Result<std::vector<uint64_t>> resolve_location(std::string_view spec);
  // "func () at file.cc:12", led by the address unless |pc| starts a line.
  std::string describe(uint64_t process_addr, bool always_address = false);
  // "main+12" or "0x1234".
  std::string symbolize(uint64_t process_addr) const;

  // --- Frames ------------------------------------------------------------
  Result<std::span<const Frame>> frames();
  Result<Frame> selected_frame();
  int selected_level() const { return selected_; }
  Status select_frame(int level);
  void print_frame(const Frame& frame, bool with_source);
  // Where a variable lives in |frame|.
  Result<Value> variable_value(const Variable& var, const Frame& frame);

  // --- Source ------------------------------------------------------------
  // Lines of a source file named by the debug info, searched for along the
  // "directory" path.
  Result<std::span<const std::string>> source(const std::string& file);
  void add_source_directory(std::string dir);
  const std::vector<std::string>& source_directories() const { return dirs_; }
  // Prints lines [first, last] of |file|, marking |mark|.
  Status list_lines(const std::string& file, int first, int last, int mark);
  // The file and line "list" continues from.
  std::string list_file;
  int list_line = 0;
  // Sets the list position around the selected frame, or main.
  void reset_list_position();

  // --- State the commands edit -------------------------------------------
  BreakpointTable& breakpoints() { return breakpoints_; }
  SignalPolicy& signal_policy(int sig) { return signals_[sig]; }
  std::vector<Display>& displays() { return displays_; }
  int add_display(std::string expression, char format);
  void show_displays();
  std::vector<Value>& value_history() { return values_; }
  std::map<std::string, Value, std::less<>>& convenience() {
    return convenience_;
  }
  Settings& settings() { return settings_; }
  Output& out() { return out_; }

  // Commands attached to the breakpoints the last stop hit. Taking them
  // clears the list.
  std::vector<std::string> take_stop_commands();

 private:
  enum class Mode { Continue, Step };
  enum class Why { Breakpoint, Stepped, Signal, Gone, Exec };

  struct Stop {
    StopEvent event;
    Why why = Why::Signal;
    std::vector<int> hit;   // user breakpoints, by id
    bool internal = false;  // an internal stop point was reached
  };

  Result<Stop> go(Mode mode);
  // Runs to |file_addr| in the frame whose frame pointer is |frame|
  // (0: any frame).
  Result<Stop> run_to(uint64_t file_addr, uint64_t frame);
  Result<Stop> step_over_call();
  Result<Stop> step_one_line(bool over_calls);
  bool breakpoint_qualifies(Breakpoint& b);
  void handle_exec();
  void after_launch();
  // Prints what happened. |from_function| is the function a step began
  // in, so the frame line is shown only when the step left it.
  void report(const Stop& stop, uint64_t from_function = 0);
  void print_source_line(uint64_t process_addr);
  void invalidate();
  Status require_live() const;
  bool frame_record_pending(const Registers& regs) const;

  Settings& settings_;
  Output& out_;
  std::optional<Image> image_;
  std::string program_;
  Inferior inferior_;
  uint64_t bias_ = 0;
  BreakpointTable breakpoints_;
  std::array<SignalPolicy, kSignalCount> signals_{};
  int pending_signal_ = 0;

  std::vector<Frame> frames_;
  bool frames_valid_ = false;
  int selected_ = 0;

  std::vector<std::string> dirs_;
  std::map<std::string, std::vector<std::string>> sources_;
  std::map<std::string, bool> missing_sources_;

  std::vector<Display> displays_;
  int next_display_ = 1;
  std::vector<Value> values_;
  std::map<std::string, Value, std::less<>> convenience_;
  std::vector<std::string> stop_commands_;
};

// "/bin/ls" for "ls": the first executable of that name on PATH.
Result<std::string> find_program(const std::string& name);

}  // namespace davedb
