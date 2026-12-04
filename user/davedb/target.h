// SPDX-License-Identifier: Apache-2.0
// The process being debugged: ptrace, wait, registers and memory. Nothing in
// here knows about symbols, breakpoints or the user interface.

#pragma once

#include "result.h"

#include <sys/ptrace.h>
#include <sys/types.h>

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

using Registers = user_pt_regs;

enum class StopKind {
  Signal,  // stopped; |signal| says why (SIGTRAP: breakpoint or step)
  Event,   // stopped at a ptrace event: exec, fork, clone
  Exited,  // gone, with |exit_code|
  Killed,  // gone, killed by |signal|
};

struct StopEvent {
  StopKind kind = StopKind::Signal;
  int signal = 0;
  int exit_code = 0;
  int event = 0;         // PTRACE_EVENT_*
  uint64_t message = 0;  // new child's pid for a fork event
  pid_t tid = 0;         // thread that stopped, 0 when the kernel did not say

  bool alive() const {
    return kind == StopKind::Signal || kind == StopKind::Event;
  }
};

struct Mapping {
  uint64_t lo = 0;
  uint64_t hi = 0;
  std::string perms;
  std::string name;
};

// Original instruction bytes to write back at an address. |size| is the
// breakpoint length (4 on aarch64, 1 on x86_64); |insn| holds those bytes
// in the low end.
struct CodePatch {
  uint64_t addr = 0;
  uint32_t insn = 0;
  uint8_t size = 4;
};

// Set by SIGINT. Inferior::wait turns it into a stop of the inferior.
void install_interrupt_handler();
bool interrupt_requested();
void clear_interrupt();

class Inferior {
 public:
  Inferior() = default;
  Inferior(const Inferior&) = delete;
  Inferior& operator=(const Inferior&) = delete;
  // Kills a launched process, detaches from an attached one.
  ~Inferior();

  // Starts |argv| under trace and leaves it stopped at the exec, before
  // its first instruction.
  Status launch(const std::vector<std::string>& argv);
  Status attach(pid_t pid);
  // Lets the process run on untraced, delivering |signal| if non-zero.
  Status detach(int signal = 0);
  Status kill();

  bool live() const { return pid_ > 0; }
  pid_t pid() const { return pid_; }
  bool attached() const { return attached_; }
  const StopEvent& stop() const { return stop_; }

  // Each resumes, waits for the next stop and returns it. |signal| is
  // delivered to the process as it resumes.
  Result<StopEvent> resume(int signal = 0);
  Result<StopEvent> step(int signal = 0);

  // Registers of the thread that stopped, cached at the stop.
  const Registers& regs() const { return regs_; }
  uint64_t pc() const { return regs_.pc; }
  Status set_regs(const Registers& regs);

  Status read(uint64_t addr, std::span<uint8_t> out) const;
  Status write(uint64_t addr, std::span<const uint8_t> data);

  template <class T>
  Result<T> read_value(uint64_t addr) const {
    T value{};
    auto ok = read(addr, std::span<uint8_t>(
                             reinterpret_cast<uint8_t*>(&value), sizeof(T)));
    if (!ok) {
      return std::unexpected(ok.error());
    }
    return value;
  }

  template <class T>
  Status write_value(uint64_t addr, const T& value) {
    return write(addr,
                 std::span<const uint8_t>(
                     reinterpret_cast<const uint8_t*>(&value), sizeof(T)));
  }

  // A NUL-terminated string of at most |limit| bytes.
  Result<std::string> read_cstring(uint64_t addr, size_t limit = 200) const;

  std::vector<pid_t> threads() const;
  std::vector<Mapping> mappings() const;
  std::string exe_path() const;
  // Lowest executable mapping of the program file itself.
  Result<uint64_t> text_base() const;

  // Stops tracing a process this one forked. The kernel attached |pid| at
  // the fork event, and its copy of the text still holds any breakpoint
  // instructions: |restore| puts the original instructions back first.
  static Status release_child(pid_t pid, std::span<const CodePatch> restore);

 private:
  Result<StopEvent> wait();
  Status read_word(uint64_t addr, uint64_t* out) const;
  Status set_options();
  void forget();

  pid_t pid_ = -1;
  bool attached_ = false;
  StopEvent stop_;
  Registers regs_{};
};

const char* signal_name(int sig);
// "SIGSEGV", "segv", "11" -> 11; 0 when unknown.
int signal_number(std::string_view name);
const char* signal_description(int sig);
constexpr int kSignalCount = 32;

}  // namespace davedb
