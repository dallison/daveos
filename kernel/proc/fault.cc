#include "fault.h"

#include "cpu.h"
#include "klog.h"
#include "process.h"
#include "ptrace.h"
#include "pty.h"
#include "signal.h"
#include "thread.h"
#include "tombstone.h"
#include "trapframe.h"
#include "vfs.h"

#include <stdio.h>

namespace {

/* The signal a fatal user fault delivers. Unknown classes fall back to
 * SIGILL so the kill path always has a valid signal. */
FaultSignal user_fault_signal(uint64_t syndrome) {
  FaultSignal s = fault_signal(syndrome);
  if (s.sig <= 0 || s.sig >= DAVEOS_NSIG) {
    return FaultSignal{DAVEOS_SIGILL, "SIGILL", "illegal instruction"};
  }
  return s;
}

void print_report(const TrapFrame* tf, uint64_t syndrome, uint64_t far,
                  uint64_t sp, bool user) {
  /* printf goes to the UART. A shell on a pty never sees that, so a user
   * fault is also queued on the process's controlling terminal. */
  Process* p = Process::current;
  uint32_t ctty = (user && p != nullptr) ? p->ctty_rdev() : 0;
  bool to_tty = ctty >= VFS_RDEV_PTS_BASE;
  if (to_tty) {
    kernel_log_capture_begin();
  }
  if (user) {
    FaultSignal s = user_fault_signal(syndrome);
    const char* name = (p != nullptr && p->name[0] != '\0') ? p->name : "?";
    unsigned pid = p != nullptr ? p->id : 0;
    printf("fault: pid %u (%s) killed by %s (%d, %s)\n", pid, name, s.name,
           s.sig, s.text);
  } else {
    printf("fault: kernel sync exception\n");
  }
  fault_print_syndrome(tf, syndrome, far, sp, user);
  fault_print_regs(tf, sp);
  fault_print_backtrace(tf, user);
  if (to_tty) {
    const char* text = nullptr;
    size_t n = 0;
    kernel_log_capture_end(&text, &n);
    pty_kernel_output(ctty, text, n);
  }
}

}  // namespace

uint64_t fault_kill_user(TrapFrame* tf, uint64_t syndrome) {
  uint64_t far = cpu_get_fault_va();
  uint64_t usp = cpu_get_user_sp();
  Process* p = Process::current;
  /* A store into an executable page can sit in the data cache while fetch
   * still sees the old bytes (often zeros, which are an undefined encoding).
   * Sync once and retry; a second fault at the same PC is a real SIGILL. */
  if (tf != nullptr && scheduler.current != nullptr &&
      fault_is_undefined(syndrome) &&
      scheduler.current->undef_retry_elr != tf->elr) {
    scheduler.current->undef_retry_elr = tf->elr;
    cpu_icache_sync();
    return reinterpret_cast<uint64_t>(tf);
  }
  /* A debugger sees the fault first, with the PC still on the instruction. */
  if (p != nullptr && tf != nullptr &&
      Ptrace::on_fault(tf, user_fault_signal(syndrome).sig)) {
    return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
  }
  if (p != nullptr && tf != nullptr) {
    FaultSignal s = user_fault_signal(syndrome);
    uint64_t handler = p->sig_handler[s.sig];
    /* A caught fault runs the handler. A fault inside that handler, or a
     * blocked signal, still kills. */
    if (daveos_sig_is_handler(handler) && tf->elr != handler &&
        (scheduler.current == nullptr ||
         (scheduler.current->sig_mask & daveos_sig_bit(s.sig)) == 0)) {
      if (scheduler.current != nullptr) {
        scheduler.current->sig_fault_addr = static_cast<uintptr_t>(far);
        scheduler.current->sig_fault_code =
            fault_is_data_permission(syndrome) ? 2 : 1; /* ACCERR / MAPERR */
      }
      p->pend_coalesced(s.sig);
      print_report(tf, syndrome, far, usp, true);
      SigDeliver delivered = Process::deliver_signals(tf);
      if (delivered == SigDeliver::Handled) {
        return reinterpret_cast<uint64_t>(tf);
      }
      if (delivered == SigDeliver::Exited ||
          delivered == SigDeliver::Stopped) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
    }
  }
  print_report(tf, syndrome, far, usp, true);
  if (p != nullptr) {
    p->exit_with_signal(user_fault_signal(syndrome).sig);
    return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
  }
  return reinterpret_cast<uint64_t>(tf);
}

void fault_report_kernel(const TrapFrame* tf, uint64_t syndrome, uint64_t far) {
  /* The vector stub subtracted TRAP_FRAME_SIZE from the faulting SP.
   * An overflow entry switched to the panic stack first and left the
   * real SP in overflow_sp. */
  uint64_t sp = reinterpret_cast<uint64_t>(tf) + TRAP_FRAME_SIZE;
  CpuLocal* cpu = this_cpu();
  bool overflow = false;
  uint64_t overflow_sp = 0;
  if (cpu != nullptr && cpu->overflow_sp != 0) {
    overflow_sp = cpu->overflow_sp;
    sp = overflow_sp;
    cpu->overflow_sp = 0;
    overflow = true;
  }
  if (cpu != nullptr && cpu->kstack_lo != 0) {
    uint64_t guard = cpu->kstack_lo - THREAD_KSTACK_GUARD;
    if (far >= guard && far < cpu->kstack_lo) {
      overflow = true;
    }
    if (sp < cpu->kstack_lo ||
        (cpu->kstack_hi != 0 && sp > cpu->kstack_hi)) {
      overflow = true;
    }
  }
  if (overflow) {
    printf("fault: kernel stack overflow\n");
  }
  print_report(tf, syndrome, far, sp, false);
  tombstone_kernel_crash(overflow ? "kernel stack overflow"
                                  : "kernel sync exception",
                         tf, syndrome, far, sp, overflow, overflow_sp);
}
