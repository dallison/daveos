#include "svc.h"

#include "daveos_syscalls.h"
#include "el0.h"
#include "process.h"
#include "uaccess.h"
#include "uart.h"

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
#define SYS_WRITE_CHUNK 128u

uint64_t sched_yield_switch(uint64_t sp);
uint64_t sched_block_switch(uint64_t sp);
void sched_sleep_current(uint32_t ticks);
uint64_t cpu_get_tpidr_el0(void);
uint64_t cpu_get_far_el1(void);

static int is_el0_page_fault(unsigned ec) {
  return ec == ESR_EC_IABT_LOWER || ec == ESR_EC_DABT_LOWER;
}

static long sys_write(TrapFrame *tf, long fd, uintptr_t buf,
                      unsigned long len) {
  (void)fd;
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
    uart_write((const char *)(uintptr_t)buf, (size_t)len);
    return (long)len;
  }

  char tmp[SYS_WRITE_CHUNK];
  unsigned long done = 0;
  while (done < len) {
    unsigned long chunk = len - done;
    if (chunk > SYS_WRITE_CHUNK) {
      chunk = SYS_WRITE_CHUNK;
    }
    if (copyin(tmp, buf + done, (size_t)chunk) != 0) {
      return -1;
    }
    uart_write(tmp, (size_t)chunk);
    done += chunk;
  }
  return (long)len;
}

static long sys_monotonic_time(TrapFrame *tf, uintptr_t out_addr) {
  int64_t value = (int64_t)sched_ticks * 10000;

  if (!trap_from_el0(tf)) {
    if (out_addr == 0) {
      return -1;
    }
    *(int64_t *)(uintptr_t)out_addr = value;
    return 0;
  }
  if (copyout(out_addr, &value, sizeof(value)) != 0) {
    return -1;
  }
  return 0;
}

static uint32_t timespec_to_ticks(const struct timespec *ts) {
  if (ts == NULL || ts->tv_sec < 0 || ts->tv_nsec < 0 ||
      ts->tv_nsec >= 1000000000L) {
    return 0;
  }
  uint64_t ticks = (uint64_t)ts->tv_sec * 100u;
  ticks += (uint64_t)ts->tv_nsec / 10000000u; /* 10 ms per tick */
  if (ticks == 0 && (ts->tv_sec != 0 || ts->tv_nsec != 0)) {
    ticks = 1;
  }
  if (ticks > 0xffffffffu) {
    ticks = 0xffffffffu;
  }
  return (uint32_t)ticks;
}

static uint32_t sys_sleep_ticks(TrapFrame *tf, uintptr_t ts_addr) {
  struct timespec ts;
  if (!trap_from_el0(tf)) {
    return timespec_to_ticks((const struct timespec *)(uintptr_t)ts_addr);
  }
  if (copyin(&ts, ts_addr, sizeof(ts)) != 0) {
    return 0;
  }
  return timespec_to_ticks(&ts);
}

uint64_t syscall_dispatch(TrapFrame *tf) {
  unsigned long number = tf->x[16];
  long a0 = (long)tf->x[0];
  long a1 = (long)tf->x[1];
  long a2 = (long)tf->x[2];
  long result = 0;

  switch (number) {
    case DAVE_SYS_WRITE:
      result = sys_write(tf, a0, (uintptr_t)a1, (unsigned long)a2);
      break;

    case DAVE_SYS_HEAP_LOCK:
      tf->spsr |= SPSR_I;
      result = 0;
      break;

    case DAVE_SYS_HEAP_UNLOCK:
      tf->spsr &= ~SPSR_I;
      result = 0;
      break;

    case DAVE_SYS_THREAD_YIELD:
      tf->x[0] = 0;
      return sched_yield_switch((uint64_t)tf);

    case DAVE_SYS_THREAD_SLEEP: {
      uint32_t ticks = sys_sleep_ticks(tf, (uintptr_t)a0);
      (void)a1; /* remaining not filled yet */
      if (ticks == 0) {
        result = -1; /* EINVAL */
        break;
      }
      tf->x[0] = 0;
      sched_sleep_current(ticks);
      return sched_block_switch((uint64_t)tf);
    }

    case DAVE_SYS_THREAD_SELF:
      result = sched_current != NULL ? (long)sched_current->id : -1;
      break;

    case DAVE_SYS_GET_TP:
      result = (long)cpu_get_tpidr_el0();
      break;

    case DAVE_SYS_MONOTONIC_TIME:
      result = sys_monotonic_time(tf, (uintptr_t)a0);
      break;

    case DAVE_SYS_GETPID:
      result = proc_current != NULL ? (long)proc_current->id : -1;
      break;

    case DAVEOS_SYS_FORK:
      if (!trap_from_el0(tf) || proc_current == NULL) {
        result = -1;
        break;
      }
      result = proc_fork(tf);
      break;

    case DAVEOS_SYS_WAITPID: {
      if (!trap_from_el0(tf) || proc_current == NULL) {
        result = -1;
        break;
      }
      int status = 0;
      if (a0 <= 0) {
        uint32_t pid = proc_wait_any(&status, 1);
        if (pid == 0) {
          result = -1;
          break;
        }
        if (a1 != 0 && copyout((uintptr_t)a1, &status, sizeof(status)) != 0) {
          result = -1;
          break;
        }
        result = (long)pid;
        break;
      }
      if (proc_wait((uint32_t)a0, &status, 1) != 0) {
        result = -1;
        break;
      }
      if (a1 != 0 && copyout((uintptr_t)a1, &status, sizeof(status)) != 0) {
        result = -1;
        break;
      }
      result = a0;
      break;
    }

    case DAVE_SYS_ABORT:
    case DAVE_SYS_EXIT:
    case DAVE_SYS_EXIT_CLEAN:
    case DAVE_SYS_THREAD_EXIT:
      tf->x[0] = (uint64_t)a0;
      if (trap_from_el0(tf)) {
        /* Free user pages, mark zombie, return from proc_run / enter_el0. */
        proc_exit_current((int)a0);
      }
      if (sched_current != NULL) {
        sched_current->state = THREAD_UNUSED;
      }
      return sched_block_switch((uint64_t)tf);

    default:
      printf("syscall: unsupported %lu\n", number);
      result = -1;
      break;
  }

  tf->x[0] = (uint64_t)result;
  return (uint64_t)tf;
}

uint64_t exception_sync_entry(uint64_t esr, uint64_t sp) {
  TrapFrame *tf = (TrapFrame *)sp;
  unsigned ec = (unsigned)((esr >> 26) & 0x3fu);

  if (ec == ESR_EC_SVC64) {
    /* AArch64 SVC: ELR already prefers the instruction after svc. */
    return syscall_dispatch(tf);
  }

  if (is_el0_page_fault(ec) && trap_from_el0(tf) && proc_current != NULL) {
    printf("fault: ESR=%016llx FAR=%016llx ELR=%016llx (kill proc %u)\n",
           (unsigned long long)esr, (unsigned long long)cpu_get_far_el1(),
           (unsigned long long)tf->elr, (unsigned)proc_current->id);
    proc_exit_current(PROC_EXIT_FAULT);
  }

  printf("SYNC: ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (unsigned long long)esr, (unsigned long long)cpu_get_far_el1(),
         (unsigned long long)tf->elr);
  uart_puts("halting\n");
  for (;;) {
  }
  return sp;
}
