#include "fault.h"

#include "cpu.h"
#include "esr.h"
#include "loadstore.h"
#include "physmem.h"
#include "process.h"
#include "uaccess.h"

#include "board.h"

#include <stdio.h>

namespace {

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
  bool have = user ? read_user_insn(tf->elr, &insn) : read_kernel_insn(tf->elr, &insn);
  if (!have) {
    return;
  }
  DecodedLoadStore dec = decode_load_store(insn);
  printf("fault:   insn %08x", static_cast<unsigned>(insn));
  if (dec.ok) {
    printf("  %s", dec.text);
    for (uint8_t i = 0; i < dec.nregs; i++) {
      unsigned r = dec.regs[i];
      printf("  x%u=%016llx", r,
             static_cast<unsigned long long>(tf->x[r]));
    }
    if (dec.uses_sp) {
      printf("  sp=%016llx", static_cast<unsigned long long>(sp));
    }
  }
  printf("\n");
}

void print_regs(const TrapFrame* tf, uint64_t sp) {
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

void print_bt(const TrapFrame* tf, bool user) {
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

void print_report(const TrapFrame* tf, uint64_t esr, uint64_t far, uint64_t sp,
                  bool user) {
  FaultDecode d = fault_decode(esr);
  if (user) {
    if (d.sig <= 0 || d.sig >= DAVEOS_NSIG) {
      d.sig = DAVEOS_SIGILL;
      d.sig_name = "SIGILL";
      d.sig_text = "illegal instruction";
    }
    Process* p = Process::current;
    const char* name = (p != nullptr && p->name[0] != '\0') ? p->name : "?";
    unsigned pid = p != nullptr ? p->id : 0;
    printf("fault: pid %u (%s) killed by %s (%d, %s)\n", pid, name, d.sig_name,
           d.sig, d.sig_text);
  } else {
    printf("fault: kernel sync exception\n");
  }
  print_insn(tf, user, sp);
  print_reason(d);
  printf("fault:   pc  %016llx  sp  %016llx\n",
         static_cast<unsigned long long>(tf->elr),
         static_cast<unsigned long long>(sp));
  if (d.far_valid) {
    printf("fault:   far %016llx  esr %016llx\n",
           static_cast<unsigned long long>(far),
           static_cast<unsigned long long>(esr));
  } else {
    printf("fault:   esr %016llx\n", static_cast<unsigned long long>(esr));
  }
  print_spsr(tf->spsr);
  print_regs(tf, sp);
  print_bt(tf, user);
}

}  // namespace

uint64_t fault_kill_user(TrapFrame* tf, uint64_t esr) {
  uint64_t far = cpu_get_fault_va();
  uint64_t usp = cpu_get_user_sp();
  FaultDecode d = fault_decode(esr);
  print_report(tf, esr, far, usp, true);
  Process* p = Process::current;
  if (p != nullptr) {
    int sig = d.sig;
    if (sig <= 0 || sig >= DAVEOS_NSIG) {
      sig = DAVEOS_SIGILL;
    }
    p->exit_with(PROC_EXIT_SIGNAL(sig));
    return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
  }
  return reinterpret_cast<uint64_t>(tf);
}

void fault_report_kernel(const TrapFrame* tf, uint64_t esr, uint64_t far) {
  /* The vector stub subtracted TRAP_FRAME_SIZE from the faulting SP. */
  uint64_t sp = reinterpret_cast<uint64_t>(tf) + TRAP_FRAME_SIZE;
  print_report(tf, esr, far, sp, false);
}
