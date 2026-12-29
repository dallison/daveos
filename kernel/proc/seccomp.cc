#include "seccomp.h"

#include "bpf/filter.h"
#include "ns.h"
#include "process.h"
#include "signal.h"
#include "trapframe.h"
#include "uaccess.h"

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <new>

namespace Seccomp {

static_assert(sizeof(sock_filter) == sizeof(Instruction));
static_assert(sizeof(sock_fprog) == 16);
static_assert(sizeof(seccomp_data) == Filter::kDataSize);

// Each thread owns its head and each installed filter owns its predecessor.
// Only the reference count changes after publication. The kernel lock
// serializes publication, syscall entry, thread creation and exit.
struct Chain {
  Filter filter;
  Chain* previous = nullptr;
  unsigned refs = 1;
  unsigned layers = 0;
  unsigned cost = 0;
};

unsigned depth(const Thread& thread) {
  return thread.seccomp ? thread.seccomp->layers : 0;
}

void detach(Thread& thread) {
  auto* head = thread.seccomp;
  thread.seccomp = nullptr;
  while (head && --head->refs == 0) {
    auto* previous = head->previous;
    delete head;
    head = previous;
  }
}

void inherit(Thread& child, const Thread& parent) {
  // A concurrent TSYNC may already have updated a linked clone during
  // CHILD_SETTID copyout. A successful TSYNC included its parent as well.
  if (child.seccomp == parent.seccomp) return;
  detach(child);
  child.seccomp = parent.seccomp;
  if (child.seccomp) ++child.seccomp->refs;
}

namespace {
constexpr unsigned kMaxPath = 32768;
constexpr unsigned kTsyncEsrch = SECCOMP_FILTER_FLAG_TSYNC_ESRCH;

bool ancestor(const Chain* candidate, const Chain* head) {
  if (!candidate) return true;
  while (head && head->layers > candidate->layers) head = head->previous;
  return head == candidate;
}

bool supported(uint32_t action) {
  switch (action) {
    case SECCOMP_RET_ALLOW:
    case SECCOMP_RET_ERRNO:
    case SECCOMP_RET_TRAP:
    case SECCOMP_RET_KILL_THREAD:
    case SECCOMP_RET_KILL_PROCESS:
      return true;
    default:
      return false;
  }
}

int64_t install(unsigned flags, uintptr_t arg) {
  if (flags & ~(SECCOMP_FILTER_FLAG_TSYNC | kTsyncEsrch)) return -DAVEOS_EINVAL;
  sock_fprog prog{};
  if (!UAccess::copyin(&prog, arg, sizeof(prog))) return -DAVEOS_EFAULT;
  if (!prog.len || prog.len > Filter::kMaxInstructions) return -DAVEOS_EINVAL;
  Thread* self = scheduler.current;
  if (!self->no_new_privs && !Ns::capable(Ns::current_user(), Ns::kCapSysAdmin))
    return -DAVEOS_EACCES;

  std::unique_ptr<Chain> next(new (std::nothrow) Chain());
  if (!next) return -DAVEOS_ENOMEM;
  {
    std::unique_ptr<Instruction[]> code(new (std::nothrow) Instruction[prog.len]);
    if (!code) return -DAVEOS_ENOMEM;
    if (!UAccess::copyin(code.get(), reinterpret_cast<uintptr_t>(prog.filter),
                         sizeof(Instruction) * prog.len)) return -DAVEOS_EFAULT;
    if (auto st = next->filter.compile(code.get(), prog.len); !st)
      return kstatus_to_errno(st);
  }

  // Copyin may have slept. From here to the last assignment there are no
  // user accesses, blocking operations or allocations. Validate every peer
  // before changing any thread, including the caller.
  if (!self->no_new_privs && !Ns::capable(Ns::current_user(), Ns::kCapSysAdmin))
    return -DAVEOS_EACCES;
  Process* p = self->proc;
  const bool sync = flags & SECCOMP_FILTER_FLAG_TSYNC;
  next->cost = prog.len + (self->seccomp ? self->seccomp->cost + 4 : 0);
  if (next->cost > kMaxPath) return -DAVEOS_ENOMEM;
  if (sync) {
    for (Thread* t = p->threads; t; t = t->proc_next) {
      if (t->uflags & THREAD_UF_EXITED) continue;
      if (!ancestor(t->seccomp, self->seccomp)) {
        if (flags & kTsyncEsrch) return -DAVEOS_ESRCH;
        return t->tid;
      }
    }
  }
  next->layers = depth(*self) + 1;
  next->previous = self->seccomp;  // transfer the old head reference
  self->seccomp = next.release();
  if (sync) {
    for (Thread* t = p->threads; t; t = t->proc_next) {
      if (t == self || (t->uflags & THREAD_UF_EXITED)) continue;
      inherit(*t, *self);
      if (self->no_new_privs) t->no_new_privs = true;
    }
  }
  return 0;
}
}  // namespace

int64_t control(unsigned operation, unsigned flags, uintptr_t arg) {
  if (operation == SECCOMP_SET_MODE_FILTER) return install(flags, arg);
  if (operation != SECCOMP_GET_ACTION_AVAIL || flags) return -DAVEOS_EINVAL;
  uint32_t action;
  if (!UAccess::copyin(&action, arg, sizeof(action))) return -DAVEOS_EFAULT;
  return supported(action) ? 0 : -DAVEOS_ENOTSUP;
}

int64_t set_mode(unsigned mode, uintptr_t program) {
  if (mode != SECCOMP_MODE_FILTER) return -DAVEOS_EINVAL;
  return install(0, program);
}

Decision evaluate(TrapFrame& frame, int64_t& result) {
  seccomp_data data{};
  data.arch = AUDIT_ARCH_AARCH64;
  data.nr = static_cast<int32_t>(frame.x[8]);
  data.instruction_pointer = frame.elr;
  for (unsigned i = 0; i < 6; ++i) data.args[i] = frame.x[i];

  uint32_t verdict = SECCOMP_RET_ALLOW;
  for (const Chain* c = scheduler.current->seccomp; c; c = c->previous) {
    uint32_t v;
    if (!c->filter.run(&data, &v) || !supported(v & SECCOMP_RET_ACTION_FULL)) {
      verdict = SECCOMP_RET_KILL_PROCESS;
      break;
    }
    // Linux compares signed action bits, keeping the newest data on ties.
    if (static_cast<int32_t>(v & SECCOMP_RET_ACTION_FULL) <
        static_cast<int32_t>(verdict & SECCOMP_RET_ACTION_FULL)) verdict = v;
  }
  const int payload = verdict & SECCOMP_RET_DATA;
  switch (verdict & SECCOMP_RET_ACTION_FULL) {
    case SECCOMP_RET_ALLOW:
      return Decision::Allow;
    case SECCOMP_RET_ERRNO:
      result = -(payload > 4095 ? 4095 : payload);
      return Decision::Return;
    case SECCOMP_RET_TRAP:
      result = static_cast<int64_t>(frame.x[0]);
      Process::current->seccomp_trap(frame, payload);
      return Decision::Return;
    case SECCOMP_RET_KILL_THREAD:
      if (Process::current->live_thread_count() > 1) {
        Process::thread_exit(DAVEOS_SIGSYS, /*thread_only=*/true);
        return Decision::Terminated;
      }
      [[fallthrough]];
    default:
      Process::current->exit_with_signal(DAVEOS_SIGSYS);
      return Decision::Terminated;
  }
}
}  // namespace Seccomp
