#include "el0.h"
#include "pmm.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "vmm.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>
#include <time.h>

void cpu_disable_irqs(void);
void cpu_enable_irqs(void);

extern char user_hello_elf[];
extern char user_hello_elf_end[];
extern char user_bye_elf[];
extern char user_bye_elf_end[];
extern char user_fault_elf[];
extern char user_fault_elf_end[];
extern char user_fork_elf[];
extern char user_fork_elf_end[];

#define STACK_SIZE 8192

static uint8_t stack_rt[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_bg[STACK_SIZE] __attribute__((aligned(16)));

static volatile uint32_t bg_loops;
static volatile uint32_t rt_wakeups;

static long run_user_elf(const char *name, char *elf, char *elf_end,
                         long expect_status) {
  size_t elf_len = (size_t)((uintptr_t)elf_end - (uintptr_t)elf);
  unsigned free_before = (unsigned)pmm_free_count();
  Process *p = proc_create_elf(elf, elf_len);
  if (p == NULL) {
    printf("proc_create_elf %s failed\n", name);
    for (;;) {
    }
  }
  uint32_t pid = p->id;
  printf("proc %u (%s): entry %lx stack %lx (pmm %u free)\n", (unsigned)pid,
         name, (unsigned long)p->entry, (unsigned long)p->stack_top,
         (unsigned)pmm_free_count());

  printf("entering EL0 (%s)\n", name);
  long status = proc_run(p);
  unsigned free_zombie = (unsigned)pmm_free_count();
  printf("zombie %u (%s) status %d (pmm %u free, was %u)\n", (unsigned)pid,
         name, (int)status, free_zombie, free_before);
  if (status != expect_status) {
    printf("unexpected status for %s\n", name);
    for (;;) {
    }
  }
  /* User pages are gone on exit; the Process struct remains until wait. */
  if (free_zombie != free_before) {
    printf("pmm leak while zombie %s\n", name);
    for (;;) {
    }
  }

  int waited = 0;
  if (proc_wait(pid, &waited, 0) != 0) {
    printf("proc_wait %s failed\n", name);
    for (;;) {
    }
  }
  if (waited != (int)expect_status) {
    printf("wait status mismatch for %s\n", name);
    for (;;) {
    }
  }
  /* Double-wait must fail; no other zombies expected here. */
  if (proc_wait(pid, NULL, 0) == 0 || proc_wait_any(NULL, 0) != 0) {
    printf("spurious wait after reap %s\n", name);
    for (;;) {
    }
  }
  printf("reaped %u (%s)\n", (unsigned)pid, name);
  return status;
}

static void rt_task(void *arg) {
  (void)arg;
  for (;;) {
    rt_wakeups++;
    cpu_disable_irqs();
    printf("rt wake %u (bg spun %u)\n", (unsigned)rt_wakeups,
           (unsigned)bg_loops);
    cpu_enable_irqs();

    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 100000000L;
    syscall(SYS_THREAD_SLEEP, &ts, NULL);
  }
}

static void bg_task(void *arg) {
  (void)arg;
  for (;;) {
    bg_loops++;
    if ((bg_loops & 0xfffff) == 0) {
      syscall(SYS_THREAD_YIELD);
    }
  }
}

int main(void) {
#ifndef __DAVECC_DAVEOS__
#error DaveOS kernel must be built with -target aarch64-unknown-daveos-davecc
#endif

  printf("Hello from DaveOS\n");

  const char *msg = "svc write ok\n";
  long n = syscall(SYS_WRITE, 1, msg, strlen(msg));
  if (n < 0) {
    printf("SYS_WRITE failed\n");
    for (;;) {
    }
  }

  char *heap = (char *)malloc(64);
  if (heap == NULL) {
    printf("malloc failed\n");
    for (;;) {
    }
  }
  strcpy(heap, "heap ok via DaveCC malloc");
  printf("%s\n", heap);
  free(heap);
  printf("free ok\n");

  pmm_init();
  vmm_init();
  proc_init();
  printf("pmm: %u free / %u pages\n", (unsigned)pmm_free_count(),
         (unsigned)pmm_total_count());

  run_user_elf("hello", user_hello_elf, user_hello_elf_end, 0);
  run_user_elf("bye", user_bye_elf, user_bye_elf_end, 42);
  run_user_elf("fault", user_fault_elf, user_fault_elf_end, PROC_EXIT_FAULT);
  run_user_elf("fork", user_fork_elf, user_fork_elf_end, 0);

  sched_init();
  if (thread_create("rt", rt_task, NULL, 1, stack_rt, STACK_SIZE) < 0 ||
      thread_create("bg", bg_task, NULL, 20, stack_bg, STACK_SIZE) < 0) {
    printf("thread_create failed\n");
    for (;;) {
    }
  }
  printf("threads + svc: sleep/yield/write\n");

  timer_init();
  printf("starting RT scheduler\n");
  sched_start();
  return 0;
}
