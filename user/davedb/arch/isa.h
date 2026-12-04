// SPDX-License-Identifier: Apache-2.0
// What changes from one machine to another: register names, the breakpoint
// instruction, how a call returns, and how a frame is built. DaveOS itself
// is aarch64, so Isa::native() is that machine. x86_64 is compiled in so
// the call ABI and the names cannot bitrot; its ptrace register file is
// not the aarch64 user_pt_regs this kernel returns.

#pragma once

#include "disasm.h"
#include "target.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

class Isa {
 public:
  virtual ~Isa() = default;

  virtual std::string_view name() const = 0;
  virtual uint16_t elf_machine() const = 0;

  virtual uint32_t breakpoint_size() const = 0;
  // Writes breakpoint_size() bytes. The caller provides that much room.
  virtual void breakpoint_bytes(uint8_t* out) const = 0;

  // How many bytes a reader must fetch to see one instruction.
  virtual uint32_t max_insn_bytes() const = 0;
  virtual Instruction disassemble(std::span<const uint8_t> bytes,
                                  uint64_t addr) const = 0;

  // 0 when |bytes| is not a call. Otherwise the process address execution
  // continues at after the call.
  virtual uint64_t call_return(uint64_t pc,
                               std::span<const uint8_t> bytes) const = 0;
  // An address inside the call that a return address came from, for line
  // lookup. |return_pc| is the address the call comes back to.
  virtual uint64_t call_site(uint64_t return_pc) const = 0;

  virtual bool is_return(std::span<const uint8_t> bytes) const = 0;
  // The instruction that makes the frame pointer describe this frame
  // (add x29, sp on aarch64, mov rbp, rsp on x86_64).
  virtual bool establishes_frame(std::span<const uint8_t> bytes) const = 0;
  // Length of the instruction at the start of |bytes|, or 0 if it is not
  // one this decoder knows. A prologue scan stops on 0.
  virtual uint32_t insn_size(std::span<const uint8_t> bytes) const = 0;

  // DWARF register numbers, or the synthetic numbers expr.h uses for the
  // aarch64 ptrace fields that are not in regs[]. link_register() is -1
  // on a machine that pushes the return address (x86_64).
  virtual int frame_pointer() const = 0;
  virtual int link_register() const = 0;
  virtual int stack_pointer() const = 0;
  virtual int program_counter() const = 0;
  virtual int flags_register() const = 0;
  virtual int return_value() const = 0;
  virtual std::string_view return_value_name() const = 0;
  // Where the return address sits relative to sp before the frame exists.
  // Used only when link_register() < 0.
  virtual int return_address_sp_offset() const = 0;

  virtual int register_number(std::string_view name, bool* narrow) const = 0;
  virtual std::string register_name(int number) const = 0;
  // Numbers "info registers" prints, in order.
  virtual void list_registers(std::vector<int>& out) const = 0;
  // Names Tab completion offers after "$", including aliases.
  virtual void completion_names(std::vector<std::string>& out) const = 0;

  virtual bool is_code_register(int number) const = 0;
  virtual bool is_flags_register(int number) const = 0;
  // Printed in hex with no decimal beside it (stack, frame, pc).
  virtual bool prints_as_address(int number) const = 0;
  virtual std::string format_flags(uint64_t bits) const = 0;

  // The aarch64 implementation reads user_pt_regs. The x86_64 one does
  // not: DaveOS has no x86_64 register file to read.
  virtual uint64_t read_register(const Registers& regs, int number) const = 0;
  virtual void write_register(Registers& regs, int number,
                              uint64_t bits) const = 0;

  static const Isa& native();
  // "aarch64" or "x86_64". Any other name is the native ISA.
  static const Isa& find(std::string_view name);
};

// DaveCC's disassembler, adapted to Instruction. |arch| is a DAsmArchitecture.
Instruction decode_instruction(int arch, std::span<const uint8_t> bytes,
                               uint64_t addr, uint32_t fallback_size);

}  // namespace davedb
