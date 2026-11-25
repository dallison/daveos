#include "svc.h"

#include "daveos_syscalls.h"
#include "el0.h"
#include "process.h"
#include "signal.h"
#include "uaccess.h"
#include "uart.h"
#include "vfs.h"

#include <davecc_guest_syscalls.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

/* SPSR_EL1 bit 7 = IRQ masked. */
#define SPSR_I (1ULL << 7)

/* ESR_EL1.EC (AArch64). */
#define ESR_EC_SVC64 0x15u
#define ESR_EC_IABT_LOWER 0x20u /* instruction abort from lower EL */
#define ESR_EC_DABT_LOWER 0x24u /* data abort from lower EL */

#define SYS_WRITE_MAX 65536u

extern "C" {
uint64_t cpu_get_tpidr_el0(void);
uint64_t cpu_get_far_el1(void);
}

namespace {

int is_el0_page_fault(unsigned ec) {
  return ec == ESR_EC_IABT_LOWER || ec == ESR_EC_DABT_LOWER;
}

long sys_write(TrapFrame* tf, long fd, uintptr_t buf, unsigned long len) {
  if (len == 0) {
    return 0;
  }
  if (len > SYS_WRITE_MAX) {
    return -1;
  }

  if (!trap_from_el0(tf)) {
    if (buf == 0) {
      return -1;
    }
    uart.write(reinterpret_cast<const char*>(buf), static_cast<size_t>(len));
    return static_cast<long>(len);
  }

  if (Process::current == nullptr) {
    return -1;
  }
  return Process::current->fds.write(static_cast<int>(fd), buf,
                                     static_cast<size_t>(len));
}

long sys_read(TrapFrame* tf, long fd, uintptr_t buf, unsigned long len) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -1;
  }
  if (len > SYS_WRITE_MAX) {
    return -1;
  }
  return Process::current->fds.read(static_cast<int>(fd), buf,
                                    static_cast<size_t>(len));
}

long sys_open(TrapFrame* tf, uintptr_t path_uaddr, int flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -1;
  }
  char path[VFS_NAME_MAX];
  if (UAccess::copyinstr(path, path_uaddr, sizeof(path)) != 0) {
    return -1;
  }
  return Process::current->fds.open(path, flags);
}

long sys_close(TrapFrame* tf, long fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -1;
  }
  return Process::current->fds.close(static_cast<int>(fd));
}

long sys_pipe(TrapFrame* tf, uintptr_t fds_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr || fds_uaddr == 0) {
    return -1;
  }
  return Process::current->fds.pipe(fds_uaddr);
}

long sys_monotonic_time(TrapFrame* tf, uintptr_t out_addr) {
  int64_t value = static_cast<int64_t>(scheduler.ticks) * 10000;

  if (!trap_from_el0(tf)) {
    if (out_addr == 0) {
      return -1;
    }
    *reinterpret_cast<int64_t*>(out_addr) = value;
    return 0;
  }
  if (UAccess::copyout(out_addr, &value, sizeof(value)) != 0) {
    return -1;
  }
  return 0;
}

uint32_t timespec_to_ticks(const struct timespec* ts) {
  if (ts == nullptr || ts->tv_sec < 0 || ts->tv_nsec < 0 ||
      ts->tv_nsec >= 1000000000L) {
    return 0;
  }
  uint64_t ticks = static_cast<uint64_t>(ts->tv_sec) * 100u;
  ticks += static_cast<uint64_t>(ts->tv_nsec) / 10000000u; /* 10 ms per tick */
  if (ticks == 0 && (ts->tv_sec != 0 || ts->tv_nsec != 0)) {
    ticks = 1;
  }
  if (ticks > 0xffffffffu) {
    ticks = 0xffffffffu;
  }
  return static_cast<uint32_t>(ticks);
}

uint32_t sys_sleep_ticks(TrapFrame* tf, uintptr_t ts_addr) {
  struct timespec ts;
  if (!trap_from_el0(tf)) {
    return timespec_to_ticks(reinterpret_cast<const struct timespec*>(ts_addr));
  }
  if (UAccess::copyin(&ts, ts_addr, sizeof(ts)) != 0) {
    return 0;
  }
  return timespec_to_ticks(&ts);
}

uint64_t syscall_dispatch(TrapFrame* tf) {
  unsigned long number = tf->x[16];
  long a0 = static_cast<long>(tf->x[0]);
  long a1 = static_cast<long>(tf->x[1]);
  long a2 = static_cast<long>(tf->x[2]);
  long a3 = static_cast<long>(tf->x[3]);
  long result = 0;

  switch (number) {
    case DAVE_SYS_WRITE:
      result = sys_write(tf, a0, static_cast<uintptr_t>(a1),
                         static_cast<unsigned long>(a2));
      if (result == VFS_IO_BLOCK) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      break;

    case DAVE_SYS_READ:
      result = sys_read(tf, a0, static_cast<uintptr_t>(a1),
                        static_cast<unsigned long>(a2));
      if (result == VFS_IO_BLOCK) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      break;

    case DAVE_SYS_OPEN:
      result = sys_open(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1));
      (void)a2; /* mode ignored */
      break;

    case DAVE_SYS_CLOSE:
      result = sys_close(tf, a0);
      break;

    case DAVE_SYS_PIPE:
      result = sys_pipe(tf, static_cast<uintptr_t>(a0));
      break;

    case DAVE_SYS_HEAP_LOCK:
      tf->spsr |= SPSR_I;
      result = 0;
      break;

    case DAVE_SYS_HEAP_UNLOCK:
      tf->spsr &= ~SPSR_I;
      result = 0;
      break;

    case DAVE_SYS_THREAD_YIELD: {
      /* Commit return value before delivery so a SigFrame saves x0==0. */
      tf->x[0] = 0;
      if (trap_from_el0(tf)) {
        int d = Process::deliver_signals(tf);
        if (d == SIG_DELIVER_EXITED) {
          return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
        }
        if (d == SIG_DELIVER_HANDLED) {
          return reinterpret_cast<uint64_t>(tf);
        }
      }
      return scheduler.yield_switch(reinterpret_cast<uint64_t>(tf));
    }

    case DAVE_SYS_THREAD_SLEEP: {
      uint32_t ticks = sys_sleep_ticks(tf, static_cast<uintptr_t>(a0));
      (void)a1; /* remaining not filled yet */
      if (ticks == 0) {
        result = -1; /* EINVAL */
        break;
      }
      tf->x[0] = 0;
      if (trap_from_el0(tf)) {
        int d = Process::deliver_signals(tf);
        if (d == SIG_DELIVER_EXITED) {
          return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
        }
        if (d == SIG_DELIVER_HANDLED) {
          return reinterpret_cast<uint64_t>(tf);
        }
      }
      scheduler.sleep_current(ticks);
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }

    case DAVE_SYS_THREAD_SELF:
      result = scheduler.current != nullptr ? static_cast<long>(scheduler.current->id)
                                        : -1;
      break;

    case DAVE_SYS_GET_TP:
      result = static_cast<long>(cpu_get_tpidr_el0());
      break;

    case DAVE_SYS_MONOTONIC_TIME:
      result = sys_monotonic_time(tf, static_cast<uintptr_t>(a0));
      break;

    case DAVE_SYS_GETPID:
      result = Process::current != nullptr
                   ? static_cast<long>(Process::current->id)
                   : -1;
      break;

    case DAVEOS_SYS_FORK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::fork(tf);
      break;

    case DAVEOS_SYS_WAITPID: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::waitpid_el0(a0 <= 0 ? 0u : static_cast<uint32_t>(a0),
                                    static_cast<uintptr_t>(a1));
      if (result == PROC_WAIT_BLOCK) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      break;
    }

    case DAVEOS_SYS_BRK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::current->brk(static_cast<uintptr_t>(a0));
      break;

    case DAVEOS_SYS_EXEC: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      char name[64];
      if (UAccess::copyinstr(name, static_cast<uintptr_t>(a0), sizeof(name)) !=
          0) {
        result = -1;
        break;
      }
      result = Process::current->exec(name, tf);
      if (result == 0) {
        /* tf rewritten for the new image; do not clobber x0 again. */
        return reinterpret_cast<uint64_t>(tf);
      }
      break;
    }

    case DAVEOS_SYS_KILL:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::kill(a0 <= 0 ? 0u : static_cast<uint32_t>(a0),
                             static_cast<int>(a1));
      break;

    case DAVEOS_SYS_SIGACTION:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::sigaction(static_cast<int>(a0),
                                  static_cast<uintptr_t>(a1),
                                  static_cast<uintptr_t>(a2));
      break;

    case DAVEOS_SYS_SIGRETURN:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::sigreturn(tf);
      if (result == 0) {
        int d = Process::deliver_signals(tf);
        if (d == SIG_DELIVER_EXITED) {
          return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
        }
        /* Registers restored (or a new handler armed); do not clobber x0. */
        return reinterpret_cast<uint64_t>(tf);
      }
      break;

    case DAVE_SYS_MMAP:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::current->mmap(static_cast<uintptr_t>(a0),
                                      static_cast<size_t>(a1),
                                      static_cast<int>(a2),
                                      static_cast<int>(a3));
      break;

    case DAVE_SYS_MUNMAP:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::current->munmap(static_cast<uintptr_t>(a0),
                                        static_cast<size_t>(a1));
      break;

    case DAVE_SYS_ABORT:
    case DAVE_SYS_EXIT:
    case DAVE_SYS_EXIT_CLEAN:
    case DAVE_SYS_THREAD_EXIT:
      tf->x[0] = static_cast<uint64_t>(a0);
      if (trap_from_el0(tf)) {
        Process::current->exit_with(static_cast<int>(a0));
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      if (scheduler.current != nullptr) {
        scheduler.current->state = THREAD_UNUSED;
      }
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));

    default:
      printf("syscall: unsupported %lu\n", number);
      result = -1;
      break;
  }

  /*
   * Write the syscall result before delivery so a caught signal's SigFrame
   * snapshots the post-syscall register state (e.g. kill's 0, not getpid).
   */
  tf->x[0] = static_cast<uint64_t>(result);

  if (trap_from_el0(tf)) {
    int d = Process::deliver_signals(tf);
    if (d == SIG_DELIVER_EXITED) {
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    if (d == SIG_DELIVER_HANDLED) {
      return reinterpret_cast<uint64_t>(tf);
    }
  }

  return reinterpret_cast<uint64_t>(tf);
}

}  // namespace

extern "C" uint64_t exception_sync_entry(uint64_t esr, uint64_t sp) {
  TrapFrame* tf = reinterpret_cast<TrapFrame*>(sp);
  unsigned ec = static_cast<unsigned>((esr >> 26) & 0x3fu);

  if (ec == ESR_EC_SVC64) {
    /* AArch64 SVC: ELR already prefers the instruction after svc. */
    return syscall_dispatch(tf);
  }

  if (is_el0_page_fault(ec) && trap_from_el0(tf) &&
      Process::current != nullptr) {
    printf("fault: ESR=%016llx FAR=%016llx ELR=%016llx (kill proc %u)\n",
           (unsigned long long)esr, (unsigned long long)cpu_get_far_el1(),
           (unsigned long long)tf->elr, (unsigned)Process::current->id);
    Process::current->exit_with(PROC_EXIT_FAULT);
    return scheduler.block_switch(sp);
  }

  printf("SYNC: ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (unsigned long long)esr, (unsigned long long)cpu_get_far_el1(),
         (unsigned long long)tf->elr);
  uart.puts("halting\n");
  for (;;) {
  }
  return sp;
}
