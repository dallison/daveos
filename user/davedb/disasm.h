// SPDX-License-Identifier: Apache-2.0
// Instruction decoding for "x/i". The decoder is DaveCC's (the disassembler
// library in c_compiler); this file only adapts it to davedb.

#pragma once

#include <cstdint>
#include <span>
#include <string>

namespace davedb {

struct Instruction {
  std::string text;  // mnemonic and operands, or ".word" when not known
  uint32_t size = 4;
  bool known = true;
  bool has_target = false;  // a direct branch or address computation
  uint64_t target = 0;      // its address, when has_target
};

// Decodes the aarch64 instruction at |addr| from its first four bytes.
Instruction disassemble_aarch64(std::span<const uint8_t> bytes, uint64_t addr);

}  // namespace davedb
