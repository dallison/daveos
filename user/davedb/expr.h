// SPDX-License-Identifier: Apache-2.0
// C-like expressions over the stopped program: variables, registers,
// memory, arithmetic, casts, member access and assignment.

#pragma once

#include "result.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace davedb {

class Debugger;

// Register numbers for the aarch64 file DaveOS ptrace returns. 0..30 are
// x0..x30. sp, pc and pstate sit beside regs[] in user_pt_regs. Another
// architecture numbers its own registers; see arch/isa.h.
constexpr int kRegSp = 31;
constexpr int kRegPc = 32;
constexpr int kRegPstate = 33;

struct Value {
  enum class Place : uint8_t { None, Memory, Register };

  // The type is |type| (an Image type index, -1 for a plain 64-bit
  // integer) with |stars| levels of pointer on top. |stars| lets "&x" and
  // "(int *) p" name pointer types the program never declared.
  int type = -1;
  int stars = 0;
  // Integers, pointers, bools, enumerators: the value. Floats: the raw
  // bits. Structs and arrays: unused, the object is at |addr|.
  uint64_t bits = 0;
  Place place = Place::None;
  uint64_t addr = 0;  // Place::Memory: process address
  int reg = 0;        // Place::Register
  bool narrow = false;  // a w register: 32 bits
  // An untyped address ($pc, $sp, a function's name): printed in hex with
  // the symbol it falls in, where a plain integer prints in decimal.
  bool address = false;
};

class Evaluator {
 public:
  explicit Evaluator(Debugger& dbg) : dbg_(dbg) {}

  Result<Value> evaluate(std::string_view text);

  // |format| is a print letter (x d u o t c a s) or 0 for the natural
  // rendering of the value's type.
  std::string format(const Value& v, char format = 0);
  std::string type_name(const Value& v) const;
  // Bytes the value occupies in the program.
  uint32_t size_of(const Value& v) const;

  // Reads the object at |addr| as type |type| with |stars| pointer levels.
  Result<Value> load(uint64_t addr, int type, int stars);
  // Writes |bits| into the place |target| names.
  Status store(const Value& target, uint64_t bits);

 private:
  friend class ExprParser;

  std::string format_at(const Value& v, char format, int depth);

  Debugger& dbg_;
};

// The native ISA's number for a register name without the "$", or -1.
// |narrow| is set for a name that writes part of the register (wN).
int register_number(std::string_view name, bool* narrow);
// The native ISA's name for that number ("x0", "sp", "pc", "pstate").
std::string register_name(int number);

}  // namespace davedb
