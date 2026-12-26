#include "klock.h"

#include "irqsave.h"
#include "spinlock.h"
#include "thread.h"

namespace {
TicketLock g_ticket;
}

void KernelLock::acquire() {
  IrqSave lock;
  CpuLocal* cpu = this_cpu();
  if (cpu->bkl_depth != 0) {
    cpu->bkl_depth++;
    return;
  }
  g_ticket.lock();
  cpu->bkl_depth = 1;
}

void KernelLock::release() {
  IrqSave lock;
  CpuLocal* cpu = this_cpu();
  if (cpu->bkl_depth == 0) {
    return;
  }
  cpu->bkl_depth--;
  if (cpu->bkl_depth == 0) {
    g_ticket.unlock();
  }
}

void KernelLock::handoff(Thread* prev, Thread* next, bool attribute) {
  CpuLocal* cpu = this_cpu();
  if (attribute && prev != nullptr) {
    prev->bkl_depth = cpu->bkl_depth;
  } else if (prev != nullptr) {
    prev->bkl_depth = 0;
  }
  bool held = cpu->bkl_depth > 0;
  bool next_needs = next != nullptr && next->bkl_depth > 0;
  if (held && !next_needs) {
    cpu->bkl_depth = 0;
    g_ticket.unlock();
  } else if (!held && next_needs) {
    g_ticket.lock();
    cpu->bkl_depth = next->bkl_depth;
  } else if (held && next_needs) {
    cpu->bkl_depth = next->bkl_depth;
  } else {
    cpu->bkl_depth = 0;
  }
}

KernelLock kernel_lock;
