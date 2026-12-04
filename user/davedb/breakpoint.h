// SPDX-License-Identifier: Apache-2.0
// Breakpoints. Addresses are file addresses, so a breakpoint set before
// "run" needs no fixing up once the load bias is known.
//
// Breakpoint instructions are in the process only while it runs: inserted
// on resume, removed at every stop. Memory read while stopped is therefore
// always the program's own.

#pragma once

#include "result.h"
#include "target.h"

#include <cstdint>
#include <string>
#include <vector>

namespace davedb {

constexpr uint32_t kBreakInstruction = 0xd4200000u;  // brk #0

struct Breakpoint {
  int id = 0;  // negative: internal, placed by step/finish/until
  uint64_t addr = 0;
  bool enabled = true;
  bool temporary = false;
  // Internal only: counts as hit only when x29 holds this value, so a
  // recursive call does not end a "next" or "finish" early. 0: any frame.
  uint64_t frame = 0;
  std::string spec;       // the location as typed
  std::string condition;  // expression; empty: always
  int ignore = 0;         // hits still to skip
  int hits = 0;
  std::vector<std::string> commands;

  bool internal() const { return id < 0; }

  // While inserted.
  bool inserted = false;
  uint32_t saved = 0;
};

class BreakpointTable {
 public:
  Breakpoint& add(uint64_t addr, std::string spec, bool temporary);
  Breakpoint& add_internal(uint64_t addr, uint64_t frame);
  bool remove(int id);
  void remove_internal();
  void clear();

  Breakpoint* find(int id);
  bool any_enabled_at(uint64_t addr) const;
  std::vector<Breakpoint>& all() { return list_; }
  const std::vector<Breakpoint>& all() const { return list_; }
  bool empty_of_user() const;

  // |bias| turns a file address into a process address. A breakpoint that
  // cannot be written is disabled and named in the returned error; the
  // others are still inserted.
  Status insert_all(Inferior& inferior, uint64_t bias);
  void remove_all(Inferior& inferior, uint64_t bias);
  // Original instructions under what is inserted now.
  std::vector<CodePatch> patches(uint64_t bias) const;

 private:
  std::vector<Breakpoint> list_;
  int next_id_ = 1;
  int next_internal_ = -1;
};

}  // namespace davedb
