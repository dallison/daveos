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

extern char user_hello[];
extern char user_hello_end[];
extern char user_bye[];
extern char user_bye_end[];
extern char user_fault[];
extern char user_fault_end[];

#define STACK_SIZE 8192

static uint8_t stack_rt[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_bg[STACK_SIZE] __attribute__((aligned(16)));

static volatile uint32_t bg_loops;
static volatile uint32_t rt_wakeups;

static long run_user_image(const char *name, char *image, char *image_end,
                           long expect_status) {
  unsigned image_len = (unsigned)((uintptr_t)image_end - (uintptr_t)image);
  unsigned free_before = (unsigned)pmm_free_count();
  Process *p = proc_create(image, image_len);
  if (p == NULL) {
    printf("proc_create %s failed\n", name);
    for (;;) {
    }
  }
  printf("proc %u (%s): VA %lx stack %lx (pmm %u free)\n", (unsigned)p->id,
         name, (unsigned long)p->entry, (unsigned long)p->stack_top,
         (unsigned)pmm_free_count());

  printf("entering EL0 (%s)\n", name);
  long status = proc_run(p);
  unsigned free_after = (unsigned)pmm_free_count();
  /* Cast status for printf: DaveCC %ld with a negative value shifts later %u. */
  printf("back from EL0 (%s) status %d (pmm %u free, was %u)\n", name,
         (int)status, free_after, free_before);
  if (status != expect_status) {
    printf("unexpected status for %s\n", name);
    for (;;) {
    }
  }
  if (free_after != free_before) {
    printf("pmm leak after %s\n", name);
    for (;;) {
    }
  }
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

  run_user_image("hello", user_hello, user_hello_end, 0);
  run_user_image("bye", user_bye, user_bye_end, 42);
  run_user_image("fault", user_fault, user_fault_end, PROC_EXIT_FAULT);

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
