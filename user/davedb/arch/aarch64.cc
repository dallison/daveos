// SPDX-License-Identifier: Apache-2.0
// AArch64, the machine DaveOS runs. Calls are one fixed-length bl or blr,
// the return address lives in x30, and the frame pointer is x29.

#include "arch/isa.h"

#include "expr.h"

#include <cstring>
#include <format>

extern "C" {
#include "disassembler.h"
}

namespace davedb {
namespace {

constexpr uint32_t kBreak = 0xd4200000u;  // brk #0
constexpr uint32_t kRet = 0xd65f03c0u;

uint32_t word_at(std::span<const uint8_t> bytes) {
  if (bytes.size() < 4) {
    return 0;
  }
  return static_cast<uint32_t>(bytes[0]) |
         (static_cast<uint32_t>(bytes[1]) << 8) |
         (static_cast<uint32_t>(bytes[2]) << 16) |
         (static_cast<uint32_t>(bytes[3]) << 24);
}

class AArch64Isa final : public Isa {
 public:
  std::string_view name() const override { return "aarch64"; }
  uint16_t elf_machine() const override { return 183; }

  uint32_t breakpoint_size() const override { return 4; }
  void breakpoint_bytes(uint8_t* out) const override {
    uint32_t word = kBreak;
    std::memcpy(out, &word, 4);
  }

  uint32_t max_insn_bytes() const override { return 4; }
  Instruction disassemble(std::span<const uint8_t> bytes,
                          uint64_t addr) const override {
    return decode_instruction(kDAsmAArch64, bytes, addr, 4);
  }

  uint64_t call_return(uint64_t pc,
                       std::span<const uint8_t> bytes) const override {
    uint32_t insn = word_at(bytes);
    // bl, or blr. Both are one word; the return address is the next word.
    if ((insn & 0xfc000000u) == 0x94000000u ||
        (insn & 0xfffffc1fu) == 0xd63f0000u) {
      return pc + 4;
    }
    return 0;
  }
  uint64_t call_site(uint64_t return_pc) const override {
    return return_pc - 4;
  }

  bool is_return(std::span<const uint8_t> bytes) const override {
    return word_at(bytes) == kRet;
  }
  bool establishes_frame(std::span<const uint8_t> bytes) const override {
    // add x29, sp, #imm. mov x29, sp is the #0 form.
    return (word_at(bytes) & 0xffc003ffu) == 0x910003fdu;
  }
  uint32_t insn_size(std::span<const uint8_t> bytes) const override {
    return bytes.size() >= 4 ? 4 : 0;
  }

  int frame_pointer() const override { return 29; }
  int link_register() const override { return 30; }
  int stack_pointer() const override { return kRegSp; }
  int program_counter() const override { return kRegPc; }
  int flags_register() const override { return kRegPstate; }
  int return_value() const override { return 0; }
  std::string_view return_value_name() const override { return "x0"; }
  int return_address_sp_offset() const override { return 0; }

  int register_number(std::string_view name, bool* narrow) const override {
    *narrow = false;
    if (name == "sp") {
      return kRegSp;
    }
    if (name == "pc") {
      return kRegPc;
    }
    if (name == "fp") {
      return frame_pointer();
    }
    if (name == "lr") {
      return link_register();
    }
    if (name == "pstate" || name == "cpsr") {
      return kRegPstate;
    }
    if (name.size() >= 2 && name.size() <= 3 &&
        (name[0] == 'x' || name[0] == 'w')) {
      int n = 0;
      for (char c : name.substr(1)) {
        if (c < '0' || c > '9') {
          return -1;
        }
        n = n * 10 + (c - '0');
      }
      if (n > 30 || (name.size() == 3 && name[1] == '0')) {
        return -1;
      }
      *narrow = name[0] == 'w';
      return n;
    }
    return -1;
  }

  std::string register_name(int number) const override {
    switch (number) {
      case kRegSp:
        return "sp";
      case kRegPc:
        return "pc";
      case kRegPstate:
        return "pstate";
      default:
        return std::format("x{}", number);
    }
  }

  void list_registers(std::vector<int>& out) const override {
    out.clear();
    for (int r = 0; r <= kRegPstate; r++) {
      out.push_back(r);
    }
  }

  void completion_names(std::vector<std::string>& out) const override {
    out.clear();
    for (int r = 0; r <= kRegPstate; r++) {
      out.push_back(register_name(r));
    }
    out.emplace_back("fp");
    out.emplace_back("lr");
  }

  bool is_code_register(int number) const override {
    return number == kRegPc || number == link_register();
  }
  bool is_flags_register(int number) const override {
    return number == kRegPstate;
  }
  bool prints_as_address(int number) const override {
    return number == kRegSp || number == kRegPc || number == frame_pointer() ||
           number == link_register();
  }
  std::string format_flags(uint64_t bits) const override {
    return std::format("{}{}{}{}", (bits >> 31) & 1 ? "N" : "-",
                       (bits >> 30) & 1 ? "Z" : "-",
                       (bits >> 29) & 1 ? "C" : "-",
                       (bits >> 28) & 1 ? "V" : "-");
  }

  uint64_t read_register(const Registers& regs, int number) const override {
    if (number == kRegSp) {
      return regs.sp;
    }
    if (number == kRegPc) {
      return regs.pc;
    }
    if (number == kRegPstate) {
      return regs.pstate;
    }
    if (number >= 0 && number < 31) {
      return regs.regs[number];
    }
    return 0;
  }
  void write_register(Registers& regs, int number,
                      uint64_t bits) const override {
    if (number == kRegSp) {
      regs.sp = bits;
    } else if (number == kRegPc) {
      regs.pc = bits;
    } else if (number == kRegPstate) {
      regs.pstate = bits;
    } else if (number >= 0 && number < 31) {
      regs.regs[number] = bits;
    }
  }
};

}  // namespace

const Isa& aarch64_isa() {
  static const AArch64Isa isa;
  return isa;
}

}  // namespace davedb
