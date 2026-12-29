// AArch64 fault decoding and dumping: ESR_EL1 classes, the faulting
// load/store, PSTATE/SPSR, and the frame-pointer chain. The portable policy
// (signals, kill, halt) lives in kernel/proc/fault.cc.

#include "fault.h"

#include "cpu.h"
#include "esr.h"
#include "loadstore.h"
#include "physmem.h"
#include "trapframe.h"
#include "uaccess.h"
#include "vmm.h"

#include <stdio.h>

namespace {

/* ESR_EL1.EC values (AArch64). */
constexpr unsigned kEcSvc64 = 0x15u;
constexpr unsigned kEcIabtLower = 0x20u;
constexpr unsigned kEcDabtLower = 0x24u;
constexpr unsigned kEcSoftStepLower = 0x32u;
constexpr unsigned kEcBrk64 = 0x3cu;
/* ISS.WnR: the faulting access was a write (data aborts). */
constexpr uint64_t kEsrIssWnr = UINT64_C(1) << 6;

unsigned esr_ec(uint64_t esr) {
  return static_cast<unsigned>((esr >> 26) & 0x3fu);
}

void print_reason(const FaultDecode& d) {
  printf("fault:   ec 0x%02x %s", d.ec, d.kind);
  if (d.detail != nullptr) {
    printf(", %s", d.detail);
    if (d.fsc < 64 && d.detail[0] == 'u') {
      printf(" 0x%02x", d.fsc);
    }
  }
  if (d.level >= 0) {
    printf(", level %d", d.level);
  } else if (d.level == -1) {
    printf(", level -1");
  }
  if (d.access != nullptr) {
    printf(", %s", d.access);
  }
  if (d.acc_bytes != 0) {
    printf(", %u bytes", d.acc_bytes);
  }
  if (d.rt < 31) {
    printf(", reg %c%u", d.rt64 ? 'x' : 'w', d.rt);
  } else if (d.rt == 31) {
    printf(", reg %s", d.rt64 ? "xzr" : "wzr");
  }
  if (d.has_imm) {
    printf(", #%lu", static_cast<unsigned long>(d.imm));
  }
  printf("\n");
}

void print_spsr(uint64_t spsr) {
  char nzcv[5];
  nzcv[0] = (spsr & (UINT64_C(1) << 31)) != 0 ? 'N' : 'n';
  nzcv[1] = (spsr & (UINT64_C(1) << 30)) != 0 ? 'Z' : 'z';
  nzcv[2] = (spsr & (UINT64_C(1) << 29)) != 0 ? 'C' : 'c';
  nzcv[3] = (spsr & (UINT64_C(1) << 28)) != 0 ? 'V' : 'v';
  nzcv[4] = '\0';
  char daif[5];
  daif[0] = (spsr & (UINT64_C(1) << 9)) != 0 ? 'D' : '-';
  daif[1] = (spsr & (UINT64_C(1) << 8)) != 0 ? 'A' : '-';
  daif[2] = (spsr & (UINT64_C(1) << 7)) != 0 ? 'I' : '-';
  daif[3] = (spsr & (UINT64_C(1) << 6)) != 0 ? 'F' : '-';
  daif[4] = '\0';
  const char* el = "EL?";
  switch (spsr & 0xfu) {
    case 0:
      el = "EL0t";
      break;
    case 4:
      el = "EL1t";
      break;
    case 5:
      el = "EL1h";
      break;
    case 8:
      el = "EL2t";
      break;
    case 9:
      el = "EL2h";
      break;
    default:
      break;
  }
  printf("fault:   spsr %016llx  %s  %s  daif %s\n",
         static_cast<unsigned long long>(spsr), el, nzcv, daif);
}

bool read_user_insn(uint64_t elr, uint32_t* out) {
  if ((elr & 3u) != 0) {
    return false;
  }
  return static_cast<bool>(
      UAccess::copyin(out, static_cast<uintptr_t>(elr), sizeof(*out)));
}

bool read_kernel_insn(uint64_t elr, uint32_t* out) {
  uintptr_t pc = static_cast<uintptr_t>(elr);
  if ((pc & 3u) != 0 || !PhysMem::contains_virt(pc) ||
      !PhysMem::contains_virt(pc + sizeof(uint32_t) - 1u)) {
    return false;
  }
  *out = *reinterpret_cast<const uint32_t*>(pc);
  return true;
}

void print_insn(const TrapFrame* tf, bool user, uint64_t sp) {
  uint32_t insn = 0;
  bool have = user ? read_user_insn(tf->elr, &insn)
                   : read_kernel_insn(tf->elr, &insn);
  if (!have) {
    return;
  }
  DecodedLoadStore dec = decode_load_store(insn);
  printf("fault:   insn %08x", static_cast<unsigned>(insn));
  if (dec.ok) {
    printf("  %s", dec.text);
    for (uint8_t i = 0; i < dec.nregs; i++) {
      unsigned r = dec.regs[i];
      printf("  x%u=%016llx", r, static_cast<unsigned long long>(tf->x[r]));
    }
    if (dec.uses_sp) {
      printf("  sp=%016llx", static_cast<unsigned long long>(sp));
    }
  }
  printf("\n");
}

/* AArch64 frame record: [fp] = previous fp, [fp + 8] = return address. */
bool user_frame(uintptr_t fp, uint64_t out[2]) {
  if ((fp & 0xfu) != 0 || fp < USER_VA_MIN || fp + 16 > USER_VA_MAX) {
    return false;
  }
  return static_cast<bool>(UAccess::copyin(out, fp, sizeof(uint64_t) * 2));
}

bool kernel_frame(uintptr_t fp, uint64_t out[2]) {
  if ((fp & 0xfu) != 0 || !PhysMem::contains_virt(fp) ||
      !PhysMem::contains_virt(fp + 15u)) {
    return false;
  }
  const uint64_t* frame = reinterpret_cast<const uint64_t*>(fp);
  out[0] = frame[0];
  out[1] = frame[1];
  return true;
}

}  // namespace

SyncTrap sync_trap_class(uint64_t syndrome) {
  switch (esr_ec(syndrome)) {
    case kEcSvc64:
      return SyncTrap::Svc;
    case kEcSoftStepLower:
      return SyncTrap::SoftStep;
    case kEcBrk64:
      return SyncTrap::Brk;
    case kEcIabtLower:
    case kEcDabtLower:
      return SyncTrap::PageFault;
    default:
      return SyncTrap::Other;
  }
}

bool fault_is_write(uint64_t syndrome) {
  if (esr_ec(syndrome) != kEcDabtLower) {
    return false;
  }
  return (syndrome & kEsrIssWnr) != 0;
}

bool fault_is_data_permission(uint64_t syndrome) {
  // DFSC 0b0011LL: permission fault at translation level LL.
  return esr_ec(syndrome) == kEcDabtLower && (syndrome & 0x3cu) == 0x0cu;
}

bool fault_is_translation(uint64_t syndrome) {
  // IFSC/DFSC 0b0001LL: translation fault at level LL.
  return sync_trap_class(syndrome) == SyncTrap::PageFault &&
         (syndrome & 0x3cu) == 0x04u;
}

bool fault_is_exec(uint64_t syndrome) {
  return esr_ec(syndrome) == kEcIabtLower;
}

bool fault_is_undefined(uint64_t syndrome) { return esr_ec(syndrome) == 0; }

uint64_t fault_trap_pc(const TrapFrame* tf) {
  return tf != nullptr ? tf->elr : 0;
}

void fault_dump_trap(const TrapFrame* tf, uint64_t syndrome, uint64_t far,
                     uint64_t sp, void* ctx, FaultDumpAppend append,
                     FaultDumpAppendF appendf, FaultDumpMapped mapped) {
  if (append == nullptr || appendf == nullptr) {
    return;
  }
  if (tf == nullptr) {
    append(ctx, "trap: (none)\n");
    return;
  }
  appendf(ctx, "esr %016llx  far %016llx\n",
          static_cast<unsigned long long>(syndrome),
          static_cast<unsigned long long>(far));
  appendf(ctx, "pc  %016llx  sp  %016llx  spsr %016llx\n",
          static_cast<unsigned long long>(tf->elr),
          static_cast<unsigned long long>(sp),
          static_cast<unsigned long long>(tf->spsr));
  for (int i = 0; i < 31; i += 3) {
    appendf(ctx, "x%-2d %016llx", i, static_cast<unsigned long long>(tf->x[i]));
    if (i + 1 < 31) {
      appendf(ctx, "  x%-2d %016llx", i + 1,
              static_cast<unsigned long long>(tf->x[i + 1]));
    }
    if (i + 2 < 31) {
      appendf(ctx, "  x%-2d %016llx", i + 2,
              static_cast<unsigned long long>(tf->x[i + 2]));
    }
    append(ctx, "\n");
  }
  appendf(ctx, "fp  %016llx  lr  %016llx\n",
          static_cast<unsigned long long>(tf->x[29]),
          static_cast<unsigned long long>(tf->x[30]));
  appendf(ctx, "fpsr %016llx  fpcr %016llx\n",
          static_cast<unsigned long long>(tf->fpsr),
          static_cast<unsigned long long>(tf->fpcr));
  for (int i = 0; i < 32; i++) {
    const uint8_t* q = tf->q[i];
    appendf(ctx, "q%-2d ", i);
    for (int b = 15; b >= 0; b--) {
      appendf(ctx, "%02x", q[b]);
    }
    append(ctx, "\n");
  }

  append(ctx, "backtrace:\n");
  appendf(ctx, "  #0 %016llx\n", static_cast<unsigned long long>(tf->elr));
  int n = 1;
  if (tf->x[30] != 0 && tf->x[30] != tf->elr) {
    appendf(ctx, "  #%d %016llx\n", n++,
            static_cast<unsigned long long>(tf->x[30]));
  }
  uintptr_t fp = static_cast<uintptr_t>(tf->x[29]);
  for (int i = 0; i < 32 && n < 32; i++) {
    if ((fp & 0xfu) != 0 || mapped == nullptr || !mapped(ctx, fp, 16)) {
      break;
    }
    const auto* frame = reinterpret_cast<const uint64_t*>(fp);
    if (frame[1] == 0) {
      break;
    }
    appendf(ctx, "  #%d %016llx\n", n++,
            static_cast<unsigned long long>(frame[1]));
    if (frame[0] <= fp) {
      break;
    }
    fp = static_cast<uintptr_t>(frame[0]);
  }

  if (mapped != nullptr && mapped(ctx, tf->elr, 4)) {
    uint32_t insn =
        *reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(tf->elr));
    appendf(ctx, "insn %08x\n", insn);
  }
}

FaultSignal fault_signal(uint64_t syndrome) {
  FaultDecode d = fault_decode(syndrome);
  return FaultSignal{d.sig, d.sig_name, d.sig_text};
}

void fault_print_syndrome(const TrapFrame* tf, uint64_t syndrome, uint64_t far,
                          uint64_t sp, bool user) {
  FaultDecode d = fault_decode(syndrome);
  print_insn(tf, user, sp);
  print_reason(d);
  printf("fault:   pc  %016llx  sp  %016llx\n",
         static_cast<unsigned long long>(tf->elr),
         static_cast<unsigned long long>(sp));
  if (d.far_valid) {
    printf("fault:   far %016llx  esr %016llx\n",
           static_cast<unsigned long long>(far),
           static_cast<unsigned long long>(syndrome));
  } else {
    printf("fault:   esr %016llx\n", static_cast<unsigned long long>(syndrome));
  }
  print_spsr(tf->spsr);
}

void fault_print_regs(const TrapFrame* tf, uint64_t sp) {
  for (int i = 0; i < 27; i += 3) {
    printf("fault:   x%-2d %016llx  x%-2d %016llx  x%-2d %016llx\n", i,
           static_cast<unsigned long long>(tf->x[i]), i + 1,
           static_cast<unsigned long long>(tf->x[i + 1]), i + 2,
           static_cast<unsigned long long>(tf->x[i + 2]));
  }
  printf("fault:   x27 %016llx  x28 %016llx\n",
         static_cast<unsigned long long>(tf->x[27]),
         static_cast<unsigned long long>(tf->x[28]));
  printf("fault:   fp  %016llx  lr  %016llx  sp  %016llx\n",
         static_cast<unsigned long long>(tf->x[29]),
         static_cast<unsigned long long>(tf->x[30]),
         static_cast<unsigned long long>(sp));
}

void fault_print_backtrace(const TrapFrame* tf, bool user) {
  int n = 0;
  printf("fault:   bt #%d %016llx\n", n++,
         static_cast<unsigned long long>(tf->elr));
  if (tf->x[30] != 0 && tf->x[30] != tf->elr) {
    printf("fault:   bt #%d %016llx\n", n++,
           static_cast<unsigned long long>(tf->x[30]));
  }
  uintptr_t fp = static_cast<uintptr_t>(tf->x[29]);
  for (int i = 0; i < 16 && n < 16; i++) {
    uint64_t frame[2] = {};
    bool ok = user ? user_frame(fp, frame) : kernel_frame(fp, frame);
    if (!ok || frame[1] == 0) {
      break;
    }
    printf("fault:   bt #%d %016llx\n", n++,
           static_cast<unsigned long long>(frame[1]));
    if (frame[0] <= fp) {
      break;
    }
    fp = static_cast<uintptr_t>(frame[0]);
  }
}
