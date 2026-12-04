// SPDX-License-Identifier: Apache-2.0
// SysV x86_64. There is no link register: a call pushes the return address,
// and the frame pointer is rbp. Register numbers are the DWARF numbers
// (rax is 0, rdx is 1, rcx is 2, rip is 16, rflags is 49).
//
// read_register does not touch user_pt_regs. That struct is the aarch64
// frame DaveOS ptrace returns, and an x86_64 port has to supply its own.

#include "arch/isa.h"

#include <format>

extern "C" {
#include "disassembler.h"
}

namespace davedb {
namespace {

constexpr int kRip = 16;
constexpr int kRflags = 49;

struct RegName {
  std::string_view name;
  int number;
  bool narrow;
};

// DWARF order, then the names gdb accepts for the same registers.
constexpr RegName kNames[] = {
    {"rax", 0, false},  {"eax", 0, true},   {"rdx", 1, false},
    {"edx", 1, true},   {"rcx", 2, false},  {"ecx", 2, true},
    {"rbx", 3, false},  {"ebx", 3, true},   {"rsi", 4, false},
    {"esi", 4, true},   {"rdi", 5, false},  {"edi", 5, true},
    {"rbp", 6, false},  {"ebp", 6, true},   {"fp", 6, false},
    {"rsp", 7, false},  {"esp", 7, true},   {"sp", 7, false},
    {"r8", 8, false},   {"r8d", 8, true},   {"r9", 9, false},
    {"r9d", 9, true},   {"r10", 10, false}, {"r10d", 10, true},
    {"r11", 11, false}, {"r11d", 11, true}, {"r12", 12, false},
    {"r12d", 12, true}, {"r13", 13, false}, {"r13d", 13, true},
    {"r14", 14, false}, {"r14d", 14, true}, {"r15", 15, false},
    {"r15d", 15, true}, {"rip", kRip, false}, {"eip", kRip, true},
    {"pc", kRip, false}, {"eflags", kRflags, false}, {"rflags", kRflags, false},
};

constexpr std::string_view kGpr[] = {
    "rax", "rdx", "rcx", "rbx", "rsi", "rdi", "rbp", "rsp",
    "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
};

// Prefixes, leaving |i| on the opcode. REX is the last prefix.
size_t skip_prefixes(std::span<const uint8_t> bytes) {
  size_t i = 0;
  while (i < bytes.size()) {
    uint8_t b = bytes[i];
    if (b == 0x66 || b == 0x67 || b == 0xf0 || b == 0xf2 || b == 0xf3 ||
        b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 || b == 0x64 ||
        b == 0x65) {
      i++;
      continue;
    }
    if (b >= 0x40 && b <= 0x4f) {
      return i + 1;
    }
    break;
  }
  return i;
}

// ModRM plus SIB and displacement, measured from the ModRM byte. 0 if the
// bytes run out before the addressing is complete.
size_t modrm_tail(std::span<const uint8_t> bytes, size_t at) {
  if (at >= bytes.size()) {
    return 0;
  }
  uint8_t modrm = bytes[at];
  uint8_t mod = modrm >> 6;
  uint8_t rm = modrm & 7;
  size_t n = 1;
  if (mod != 3 && rm == 4) {
    if (at + 1 >= bytes.size()) {
      return 0;
    }
    uint8_t sib = bytes[at + 1];
    n++;
    uint8_t base = sib & 7;
    if (mod == 0 && base == 5) {
      n += 4;
    } else if (mod == 1) {
      n += 1;
    } else if (mod == 2) {
      n += 4;
    }
  } else if (mod == 1) {
    n += 1;
  } else if (mod == 2) {
    n += 4;
  } else if (mod == 0 && rm == 5) {
    n += 4;
  }
  if (at + n > bytes.size()) {
    return 0;
  }
  return n;
}

class X86_64Isa final : public Isa {
 public:
  std::string_view name() const override { return "x86_64"; }
  uint16_t elf_machine() const override { return 62; }

  uint32_t breakpoint_size() const override { return 1; }
  void breakpoint_bytes(uint8_t* out) const override { out[0] = 0xcc; }

  uint32_t max_insn_bytes() const override { return 15; }
  Instruction disassemble(std::span<const uint8_t> bytes,
                          uint64_t addr) const override {
    return decode_instruction(kDAsmX86_64, bytes, addr, 1);
  }

  uint64_t call_return(uint64_t pc,
                       std::span<const uint8_t> bytes) const override {
    size_t i = skip_prefixes(bytes);
    if (i >= bytes.size()) {
      return 0;
    }
    // call rel32. The immediate is four bytes even with a REX prefix.
    if (bytes[i] == 0xe8) {
      if (i + 5 > bytes.size()) {
        return 0;
      }
      return pc + i + 5;
    }
    // FF /2 is call r/m, FF /3 is call far m16:64.
    if (bytes[i] != 0xff || i + 1 >= bytes.size()) {
      return 0;
    }
    uint8_t reg = (bytes[i + 1] >> 3) & 7;
    if (reg != 2 && reg != 3) {
      return 0;
    }
    size_t tail = modrm_tail(bytes, i + 1);
    if (tail == 0) {
      return 0;
    }
    return pc + i + 1 + tail;
  }

  uint64_t call_site(uint64_t return_pc) const override {
    // The last byte of the call, so a call of any length still contains it.
    return return_pc - 1;
  }

  bool is_return(std::span<const uint8_t> bytes) const override {
    size_t i = skip_prefixes(bytes);
    if (i >= bytes.size()) {
      return false;
    }
    uint8_t op = bytes[i];
    return op == 0xc3 || op == 0xcb || op == 0xc2 || op == 0xca;
  }

  bool establishes_frame(std::span<const uint8_t> bytes) const override {
    // mov %rsp, %rbp. REX.W makes it 48 89 e5; the 32-bit form is 89 e5.
    size_t i = skip_prefixes(bytes);
    return i + 1 < bytes.size() && bytes[i] == 0x89 && bytes[i + 1] == 0xe5;
  }

  uint32_t insn_size(std::span<const uint8_t> bytes) const override {
    size_t i = skip_prefixes(bytes);
    if (i >= bytes.size()) {
      return 0;
    }
    uint8_t op = bytes[i];
    auto sized = [&](size_t n) -> uint32_t {
      if (n == 0 || i + n > bytes.size() || i + n > 15) {
        return 0;
      }
      return static_cast<uint32_t>(i + n);
    };
    if ((op >= 0x50 && op <= 0x5f) || op == 0x90 || op == 0xc3 || op == 0xcb ||
        op == 0xc9 || op == 0xcc) {
      return sized(1);
    }
    if (op == 0xc2 || op == 0xca) {
      return sized(3);
    }
    if (op == 0xe8 || op == 0xe9 || op == 0x68) {
      return sized(5);
    }
    if (op == 0xeb || (op >= 0x70 && op <= 0x7f) || op == 0x6a) {
      return sized(2);
    }
    // add/or/adc/sbb/and/sub/xor/cmp eax, imm32, with or without REX.W.
    if (op == 0x05 || op == 0x0d || op == 0x15 || op == 0x1d || op == 0x25 ||
        op == 0x2d || op == 0x35 || op == 0x3d) {
      return sized(5);
    }
    if (op == 0x0f) {
      if (i + 1 >= bytes.size()) {
        return 0;
      }
      uint8_t op2 = bytes[i + 1];
      if (op2 >= 0x80 && op2 <= 0x8f) {
        return sized(6);
      }
      // endbr64 is f3 0f 1e fa: two opcode bytes and a ModRM.
      if (op2 == 0x1e) {
        size_t tail = modrm_tail(bytes, i + 2);
        return tail == 0 ? 0 : sized(2 + tail);
      }
      return 0;
    }
    bool modrm = op == 0x89 || op == 0x8b || op == 0x8d || op == 0x85 ||
                 op == 0x87 || op == 0x88 || op == 0x8a || op == 0x01 ||
                 op == 0x03 || op == 0x29 || op == 0x2b || op == 0x31 ||
                 op == 0x33 || op == 0x39 || op == 0x3b || op == 0xff ||
                 op == 0x80 || op == 0x81 || op == 0x83;
    if (!modrm) {
      return 0;
    }
    size_t tail = modrm_tail(bytes, i + 1);
    if (tail == 0) {
      return 0;
    }
    size_t imm = (op == 0x80 || op == 0x83) ? 1 : op == 0x81 ? 4 : 0;
    return sized(1 + tail + imm);
  }

  int frame_pointer() const override { return 6; }
  int link_register() const override { return -1; }
  int stack_pointer() const override { return 7; }
  int program_counter() const override { return kRip; }
  int flags_register() const override { return kRflags; }
  int return_value() const override { return 0; }
  std::string_view return_value_name() const override { return "rax"; }
  int return_address_sp_offset() const override { return 0; }

  int register_number(std::string_view name, bool* narrow) const override {
    *narrow = false;
    for (const RegName& row : kNames) {
      if (row.name == name) {
        *narrow = row.narrow;
        return row.number;
      }
    }
    return -1;
  }

  std::string register_name(int number) const override {
    if (number >= 0 && number < 16) {
      return std::string(kGpr[number]);
    }
    if (number == kRip) {
      return "rip";
    }
    if (number == kRflags) {
      return "eflags";
    }
    return std::format("r{}", number);
  }

  void list_registers(std::vector<int>& out) const override {
    out.clear();
    for (int r = 0; r < 16; r++) {
      out.push_back(r);
    }
    out.push_back(kRip);
    out.push_back(kRflags);
  }

  void completion_names(std::vector<std::string>& out) const override {
    out.clear();
    for (const RegName& row : kNames) {
      out.emplace_back(row.name);
    }
  }

  bool is_code_register(int number) const override { return number == kRip; }
  bool is_flags_register(int number) const override {
    return number == kRflags;
  }
  bool prints_as_address(int number) const override {
    return number == 6 || number == 7 || number == kRip;
  }
  std::string format_flags(uint64_t bits) const override {
    auto one = [&](unsigned shift, char letter) {
      return (bits >> shift) & 1 ? letter : '-';
    };
    // CF PF AF ZF SF DF OF, in flag-bit order.
    return std::format("{}{}{}{}{}{}{}", one(0, 'C'), one(2, 'P'), one(4, 'A'),
                       one(6, 'Z'), one(7, 'S'), one(10, 'D'), one(11, 'O'));
  }

  uint64_t read_register(const Registers&, int) const override { return 0; }
  void write_register(Registers&, int, uint64_t) const override {}
};

}  // namespace

const Isa& x86_64_isa() {
  static const X86_64Isa isa;
  return isa;
}

}  // namespace davedb
