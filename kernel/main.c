#include "thread.h"
#include "timer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cpu_disable_irqs(void);
void cpu_enable_irqs(void);

#define STACK_SIZE 8192

static uint8_t stack_rt[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_bg[STACK_SIZE] __attribute__((aligned(16)));

static volatile uint32_t bg_loops;
static volatile uint32_t rt_wakeups;

static void print_locked(const char *s) {
  cpu_disable_irqs();
  printf("%s", s);
  cpu_enable_irqs();
}

/*
 * High-priority periodic task: wake every 10 ticks (100 ms at 100 Hz).
 * Must preempt the background spinner whenever it becomes ready.
 */
static void rt_task(void *arg) {
  (void)arg;
  for (;;) {
    rt_wakeups++;
    cpu_disable_irqs();
    printf("rt wake %u (bg spun %u)\n", (unsigned)rt_wakeups,
           (unsigned)bg_loops);
    cpu_enable_irqs();
    thread_delay(10);
  }
}

/* Low-priority CPU hog — only runs when RT is sleeping. */
static void bg_task(void *arg) {
  (void)arg;
  for (;;) {
    bg_loops++;
  }
}

int main(void) {
  printf("Hello from DaveOS\n");

  char *msg = (char *)malloc(64);
  if (msg == NULL) {
    printf("malloc failed\n");
    for (;;) {
    }
  }
  strcpy(msg, "heap ok via DaveCC malloc");
  printf("%s\n", msg);
  free(msg);
  printf("free ok\n");

  sched_init();
  if (thread_create("rt", rt_task, NULL, 1, stack_rt, STACK_SIZE) < 0 ||
      thread_create("bg", bg_task, NULL, 20, stack_bg, STACK_SIZE) < 0) {
    printf("thread_create failed\n");
    for (;;) {
    }
  }
  printf("threads: rt prio 1, bg prio 20, tick 100 Hz\n");

  timer_init();
  print_locked("starting RT scheduler\n");
  sched_start();
  return 0;
}
