#include "svc.h"

#include "el0.h"
#include "uart.h"
#include "vmm.h"

#include <davecc_guest_syscalls.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

/* SPSR_EL1 bit 7 = IRQ masked. */
#define SPSR_I (1ULL << 7)

/* ESR_EL1.EC for SVC from AArch64. */
#define ESR_EC_SVC64 0x15u

uint64_t sched_yield_switch(uint64_t sp);
uint64_t sched_block_switch(uint64_t sp);
void sched_sleep_current(uint32_t ticks);
uint64_t cpu_get_tpidr_el0(void);
uint64_t cpu_get_far_el1(void);

static long sys_write(long fd, const char *buf, unsigned long len) {
  (void)fd;
  if (buf == NULL) {
    return -1;
  }
  uart_write(buf, (size_t)len);
  return (long)len;
}

static long sys_monotonic_time(int64_t *out) {
  if (out == NULL) {
    return -1;
  }
  /* 100 Hz tick → microseconds. */
  *out = (int64_t)sched_ticks * 10000;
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

uint64_t syscall_dispatch(TrapFrame *tf) {
  unsigned long number = tf->x[16];
  long a0 = (long)tf->x[0];
  long a1 = (long)tf->x[1];
  long a2 = (long)tf->x[2];
  long result = 0;

  switch (number) {
    case DAVE_SYS_WRITE:
      result = sys_write(a0, (const char *)(uintptr_t)a1, (unsigned long)a2);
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
      uint32_t ticks =
          timespec_to_ticks((const struct timespec *)(uintptr_t)a0);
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
      result = sys_monotonic_time((int64_t *)(uintptr_t)a0);
      break;

    case DAVE_SYS_ABORT:
    case DAVE_SYS_EXIT:
    case DAVE_SYS_EXIT_CLEAN:
    case DAVE_SYS_THREAD_EXIT:
      tf->x[0] = (uint64_t)a0;
      if (trap_from_el0(tf)) {
        /* Bootstrap enter_el0(): restore kernel TTBR0, return to caller. */
        vmm_activate_kernel();
        el0_resume_kernel();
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
    /* Point ELR at the instruction after svc. */
    tf->elr += 4;
    return syscall_dispatch(tf);
  }

  printf("SYNC: ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (unsigned long long)esr, (unsigned long long)cpu_get_far_el1(),
         (unsigned long long)tf->elr);
  uart_puts("halting\n");
  for (;;) {
  }
  return sp;
}
