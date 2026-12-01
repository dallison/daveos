#include "esr.h"

namespace {

constexpr int kSigIll = 4;
constexpr int kSigTrap = 5;
constexpr int kSigBus = 7;
constexpr int kSigFpe = 8;
constexpr int kSigSegv = 11;

struct FscInfo {
  const char* detail;
  int sig;
  int level;
};

const char* sig_name(int sig) {
  switch (sig) {
    case kSigIll:
      return "SIGILL";
    case kSigTrap:
      return "SIGTRAP";
    case kSigBus:
      return "SIGBUS";
    case kSigFpe:
      return "SIGFPE";
    case kSigSegv:
      return "SIGSEGV";
    default:
      return "SIG?";
  }
}

const char* sig_text(int sig) {
  switch (sig) {
    case kSigIll:
      return "illegal instruction";
    case kSigTrap:
      return "trace or breakpoint";
    case kSigBus:
      return "bus error";
    case kSigFpe:
      return "floating-point exception";
    case kSigSegv:
      return "segmentation fault";
    default:
      return "fault";
  }
}

/* DFSC / IFSC from the ARM ARM. Low two bits are the level for the grouped
 * codes; the explicit cases are the status values that do not follow that. */
FscInfo decode_fsc(unsigned fsc) {
  switch (fsc) {
    case 0x10:
      return {"synchronous external abort", kSigBus, -2};
    case 0x11:
      return {"tag check fault", kSigSegv, -2};
    case 0x13:
      return {"external abort on page-table walk", kSigBus, -1};
    case 0x18:
      return {"parity or ECC error", kSigBus, -2};
    case 0x1b:
      return {"parity error on page-table walk", kSigBus, -1};
    case 0x21:
      return {"alignment fault", kSigBus, -2};
    case 0x30:
      return {"TLB conflict abort", kSigBus, -2};
    case 0x31:
      return {"unsupported atomic update", kSigBus, -2};
    default:
      break;
  }

  unsigned group = fsc >> 2;
  int level = static_cast<int>(fsc & 3u);
  switch (group) {
    case 0:
      return {"address size fault", kSigSegv, level};
    case 1:
      return {"translation fault", kSigSegv, level};
    case 2:
      if (level == 0) {
        return {"unknown fault status", kSigSegv, -2};
      }
      return {"access flag fault", kSigSegv, level};
    case 3:
      if (level == 0) {
        return {"unknown fault status", kSigSegv, -2};
      }
      return {"permission fault", kSigSegv, level};
    case 5:
      return {"external abort on page-table walk", kSigBus, level};
    case 7:
      return {"parity error on page-table walk", kSigBus, level};
    default:
      return {"unknown fault status", kSigSegv, -2};
  }
}

void fill_abort(FaultDecode* d, uint32_t iss, bool data) {
  FscInfo fsc = decode_fsc(iss & 0x3fu);
  d->detail = fsc.detail;
  d->sig = fsc.sig;
  d->level = fsc.level;
  d->fsc = iss & 0x3fu;
  /* FnV: FAR was not updated for this abort. */
  d->far_valid = (iss & (1u << 10)) == 0;
  if (!data) {
    d->access = "exec";
    return;
  }
  bool write = (iss & (1u << 6)) != 0;
  bool cache_maint = (iss & (1u << 8)) != 0;
  if (cache_maint && !write) {
    d->access = "cache maintenance";
  } else {
    d->access = write ? "write" : "read";
  }
  /* ISV: the abort recorded the load/store register and access size. */
  if ((iss & (1u << 24)) == 0) {
    return;
  }
  unsigned sas = (iss >> 22) & 3u;
  d->acc_bytes = 1u << sas;
  d->rt = (iss >> 16) & 31u;
  d->rt64 = (iss & (1u << 15)) != 0;
}

FaultDecode make(unsigned ec, int sig, const char* kind) {
  FaultDecode d{};
  d.ec = ec;
  d.sig = sig;
  d.sig_name = sig == 0 ? "" : sig_name(sig);
  d.sig_text = sig == 0 ? "" : sig_text(sig);
  d.kind = kind;
  d.detail = nullptr;
  d.access = nullptr;
  d.level = -2;
  d.far_valid = false;
  d.rt = 32;
  d.rt64 = false;
  d.acc_bytes = 0;
  d.imm = 0;
  d.has_imm = false;
  d.fsc = 64;
  return d;
}

}  // namespace

FaultDecode fault_decode(uint64_t esr) {
  unsigned ec = static_cast<unsigned>((esr >> 26) & 0x3fu);
  uint32_t iss = static_cast<uint32_t>(esr & 0x1ffffffu);

  switch (ec) {
    case 0x00:
      return make(ec, kSigIll, "unknown reason");
    case 0x07:
      return make(ec, kSigIll, "simd or fp access");
    case 0x0e:
      return make(ec, kSigIll, "illegal execution state");
    case 0x11:
      return make(ec, kSigIll, "aarch32 svc");
    case 0x12:
      return make(ec, kSigIll, "hvc");
    case 0x15:
      return make(ec, 0, "svc");
    case 0x16:
      return make(ec, kSigIll, "smc");
    case 0x18:
      return make(ec, kSigIll, "system register");
    case 0x19:
      return make(ec, kSigIll, "sve access");
    case 0x1a:
      return make(ec, kSigIll, "eret");
    case 0x1c:
      return make(ec, kSigIll, "pointer authentication");
    case 0x20:
    case 0x21: {
      FaultDecode d = make(ec, kSigSegv, "instruction abort");
      fill_abort(&d, iss, false);
      d.sig_name = sig_name(d.sig);
      d.sig_text = sig_text(d.sig);
      return d;
    }
    case 0x22: {
      FaultDecode d = make(ec, kSigBus, "pc alignment fault");
      d.far_valid = true;
      return d;
    }
    case 0x24:
    case 0x25: {
      FaultDecode d = make(ec, kSigSegv, "data abort");
      fill_abort(&d, iss, true);
      d.sig_name = sig_name(d.sig);
      d.sig_text = sig_text(d.sig);
      return d;
    }
    case 0x26:
      return make(ec, kSigBus, "sp alignment fault");
    case 0x28:
      return make(ec, kSigFpe, "aarch32 floating-point trap");
    case 0x2c: {
      FaultDecode d = make(ec, kSigFpe, "floating-point trap");
      if ((iss & (1u << 23)) != 0) {
        if ((iss & 1u) != 0) {
          d.detail = "invalid operation";
        } else if ((iss & 2u) != 0) {
          d.detail = "divide by zero";
        } else if ((iss & 4u) != 0) {
          d.detail = "overflow";
        } else if ((iss & 8u) != 0) {
          d.detail = "underflow";
        } else if ((iss & 16u) != 0) {
          d.detail = "inexact";
        } else if ((iss & 128u) != 0) {
          d.detail = "input denormal";
        }
      }
      return d;
    }
    case 0x30:
    case 0x31:
      return make(ec, kSigTrap, "hardware breakpoint");
    case 0x32:
    case 0x33:
      return make(ec, kSigTrap, "single step");
    case 0x34:
    case 0x35: {
      FaultDecode d = make(ec, kSigTrap, "watchpoint");
      d.far_valid = true;
      return d;
    }
    case 0x38: {
      FaultDecode d = make(ec, kSigTrap, "aarch32 bkpt");
      d.imm = iss & 0xffffu;
      d.has_imm = true;
      return d;
    }
    case 0x3c: {
      FaultDecode d = make(ec, kSigTrap, "brk");
      d.imm = iss & 0xffffu;
      d.has_imm = true;
      return d;
    }
    default:
      return make(ec, kSigIll, "unclassified");
  }
}
