#pragma once

#include <stdint.h>

/*
 * AArch64 ABI facts the portable kernel needs: ELF machine and relocation
 * kinds for the loaders, the TLS control block size, and the ptrace register
 * layouts (Linux aarch64 user_pt_regs / user_fpsimd_state).
 */

/* ELF e_machine for this architecture. */
#define ELF_MACHINE_NATIVE 183 /* EM_AARCH64 */

#ifndef R_AARCH64_NONE
#define R_AARCH64_NONE 0
#endif
#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif
#ifndef R_AARCH64_RELATIVE
#define R_AARCH64_RELATIVE 1027
#endif

/* What a dynamic relocation type asks the loader to do. */
enum class ElfRelocKind : uint8_t {
  None,      /* no-op */
  Relative,  /* base + addend */
  Symbol,    /* symbol address (+ addend) */
  JumpSlot,  /* symbol address; the addend is not used */
  Unsupported,
};

inline ElfRelocKind elf_reloc_kind(uint32_t type) {
  switch (type) {
    case R_AARCH64_NONE:
      return ElfRelocKind::None;
    case R_AARCH64_RELATIVE:
      return ElfRelocKind::Relative;
    case R_AARCH64_GLOB_DAT:
    case R_AARCH64_ABS64:
      return ElfRelocKind::Symbol;
    case R_AARCH64_JUMP_SLOT:
      return ElfRelocKind::JumpSlot;
    default:
      return ElfRelocKind::Unsupported;
  }
}

/* Bytes of TCB that precede the static TLS block; TPIDR_EL0 points at it. */
inline constexpr unsigned kTlsTcbSize = 16;

/* Linux aarch64 user_pt_regs (PTRACE_GETREGS). */
struct DaveOsUserRegs {
  uint64_t regs[31];
  uint64_t sp;
  uint64_t pc;
  uint64_t pstate;
};

/* Linux aarch64 user_fpsimd_state (PTRACE_GETREGSET NT_PRFPREG). */
struct DaveOsUserFpsimd {
  uint8_t vregs[32][16];
  uint32_t fpsr;
  uint32_t fpcr;
  uint8_t padding[8];
};
static_assert(sizeof(DaveOsUserFpsimd) == 528,
              "NT_PRFPREG must match Linux aarch64 user_fpsimd_state");
