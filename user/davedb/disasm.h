// SPDX-License-Identifier: Apache-2.0
// One decoded instruction, as "x/i" prints it. The bytes are decoded by
// the ISA (arch/) through DaveCC's disassembler.

#pragma once

#include <cstdint>
#include <string>

namespace davedb {

struct Instruction {
  std::string text;  // mnemonic and operands, or ".word" when not known
  uint32_t size = 4;
  bool known = true;
  bool has_target = false;  // a direct branch or address computation
  uint64_t target = 0;      // its address, when has_target
};

}  // namespace davedb
