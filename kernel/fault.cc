#include "fault.h"

#include "cpu.h"
#include "process.h"
#include "signal.h"
#include "thread.h"
#include "trapframe.h"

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
  if (user) {
    FaultSignal s = user_fault_signal(syndrome);
    Process* p = Process::current;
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
}

}  // namespace

uint64_t fault_kill_user(TrapFrame* tf, uint64_t syndrome) {
  uint64_t far = cpu_get_fault_va();
  uint64_t usp = cpu_get_user_sp();
  print_report(tf, syndrome, far, usp, true);
  Process* p = Process::current;
  if (p != nullptr) {
    p->exit_with_signal(user_fault_signal(syndrome).sig);
    return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
  }
  return reinterpret_cast<uint64_t>(tf);
}

void fault_report_kernel(const TrapFrame* tf, uint64_t syndrome, uint64_t far) {
  /* The vector stub subtracted TRAP_FRAME_SIZE from the faulting SP. */
  uint64_t sp = reinterpret_cast<uint64_t>(tf) + TRAP_FRAME_SIZE;
  print_report(tf, syndrome, far, sp, false);
}
