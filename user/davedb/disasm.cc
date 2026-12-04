// SPDX-License-Identifier: Apache-2.0

#include "disasm.h"

// The disassembler is a C library and its header has no C++ guards.
extern "C" {
#include "disassembler.h"
}

namespace davedb {

Instruction disassemble_aarch64(std::span<const uint8_t> bytes, uint64_t addr) {
  DAsmInstruction inst = {};
  Instruction out;
  if (!DAsmDisassembleInstruction(kDAsmAArch64, bytes.data(), bytes.size(),
                                  addr, &inst)) {
    out.text = ".word 0x0";
    out.known = false;
    return out;
  }
  out.text = inst.text;
  out.known = inst.known;
  out.size = inst.size != 0 ? static_cast<uint32_t>(inst.size) : 4;
  out.has_target = inst.has_target_address;
  out.target = inst.target_address;
  return out;
}

}  // namespace davedb
