// SPDX-License-Identifier: Apache-2.0

#include "arch/isa.h"

#include "expr.h"

extern "C" {
#include "disassembler.h"
}

namespace davedb {

const Isa& aarch64_isa();
const Isa& x86_64_isa();

const Isa& Isa::native() { return aarch64_isa(); }

const Isa& Isa::find(std::string_view name) {
  if (name == "x86_64" || name == "amd64") {
    return x86_64_isa();
  }
  if (name == "aarch64" || name == "arm64") {
    return aarch64_isa();
  }
  return native();
}

int register_number(std::string_view name, bool* narrow) {
  return Isa::native().register_number(name, narrow);
}

std::string register_name(int number) {
  return Isa::native().register_name(number);
}

Instruction decode_instruction(int arch, std::span<const uint8_t> bytes,
                               uint64_t addr, uint32_t fallback_size) {
  DAsmInstruction inst = {};
  Instruction out;
  out.size = fallback_size;
  if (bytes.empty() ||
      !DAsmDisassembleInstruction(static_cast<DAsmArchitecture>(arch),
                                  bytes.data(), bytes.size(), addr, &inst)) {
    out.text = ".word 0x0";
    out.known = false;
    return out;
  }
  out.text = inst.text;
  out.known = inst.known;
  out.size = inst.size != 0 ? static_cast<uint32_t>(inst.size) : fallback_size;
  out.has_target = inst.has_target_address;
  out.target = inst.target_address;
  return out;
}

}  // namespace davedb
