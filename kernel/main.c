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

#define STACK_SIZE 8192

static uint8_t stack_rt[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_bg[STACK_SIZE] __attribute__((aligned(16)));

static volatile uint32_t bg_loops;
static volatile uint32_t rt_wakeups;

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

  unsigned image_len = (unsigned)(user_hello_end - user_hello);
  unsigned free_before = (unsigned)pmm_free_count();
  Process *hello = proc_create(user_hello, image_len);
  if (hello == NULL) {
    printf("proc_create failed\n");
    for (;;) {
    }
  }
  printf("proc %u: VA %lx stack %lx (pmm %u free)\n", (unsigned)hello->id,
         (unsigned long)hello->entry, (unsigned long)hello->stack_top,
         (unsigned)pmm_free_count());

  printf("entering EL0\n");
  long status = proc_run(hello);
  printf("back from EL0 status %ld (pmm %u free, was %u)\n", status,
         (unsigned)pmm_free_count(), free_before);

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
