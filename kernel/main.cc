#include "el0.h"
#include "irqsave.h"
#include "mutex.h"
#include "pmm.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "uart.h"
#include "userimg.h"
#include "vfs.h"
#include "vmm.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>
#include <time.h>

extern "C" {

extern char user_hello_elf[];
extern char user_hello_elf_end[];
extern char user_bye_elf[];
extern char user_bye_elf_end[];
extern char user_fault_elf[];
extern char user_fault_elf_end[];
extern char user_fork_elf[];
extern char user_fork_elf_end[];
extern char user_cow_elf[];
extern char user_cow_elf_end[];
extern char user_mem_elf[];
extern char user_mem_elf_end[];
extern char user_exec_elf[];
extern char user_exec_elf_end[];
extern char user_fs_elf[];
extern char user_fs_elf_end[];
extern char user_pipe_elf[];
extern char user_pipe_elf_end[];
extern char user_signal_elf[];
extern char user_signal_elf_end[];
extern char user_sighandler_elf[];
extern char user_sighandler_elf_end[];
extern char user_sigmask_elf[];
extern char user_sigmask_elf_end[];
extern char user_sigstop_elf[];
extern char user_sigstop_elf_end[];
extern char user_eventfd_elf[];
extern char user_eventfd_elf_end[];
extern char user_timerfd_elf[];
extern char user_timerfd_elf_end[];
extern char user_poll_elf[];
extern char user_poll_elf_end[];
extern char user_select_elf[];
extern char user_select_elf_end[];
extern char user_epoll_elf[];
extern char user_epoll_elf_end[];
extern char user_sendfd_elf[];
extern char user_sendfd_elf_end[];
extern char user_console_elf[];
extern char user_console_elf_end[];
extern char user_argtest_elf[];
extern char user_argtest_elf_end[];
extern char user_libc_demo_elf[];
extern char user_libc_demo_elf_end[];
extern char user_shell_elf[];
extern char user_shell_elf_end[];
extern char user_shm_demo_elf[];
extern char user_shm_demo_elf_end[];
extern char user_thread_demo_elf[];
extern char user_thread_demo_elf_end[];
extern char user_dyn_demo_elf[];
extern char user_dyn_demo_elf_end[];
extern char user_dyn_exec_elf[];
extern char user_dyn_exec_elf_end[];
extern char user_libc_dyn_elf[];
extern char user_libc_dyn_elf_end[];
}

#define STACK_SIZE THREAD_KSTACK_SIZE

static uint8_t stack_init[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_rt[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_bg[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_pi_l[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_pi_m[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_pi_h[STACK_SIZE] __attribute__((aligned(16)));

static volatile uint32_t bg_loops;
static volatile uint32_t rt_wakeups;

/* Priority-inheritance demo: L=20 holds, H=1 blocks (boosts L), M=10 burns. */
static Mutex pi_mtx;
static volatile int pi_state;
static volatile int pi_ok;

static void pi_low(void* arg) {
  (void)arg;
  pi_mtx.lock();
  pi_state = 1;
  while (pi_state < 2) {
    thread_yield();
  }
  for (volatile uint32_t i = 0; i < 200000u; i++) {
  }
  pi_mtx.unlock();
  for (;;) {
    scheduler.delay(10000);
  }
}

static void pi_high(void* arg) {
  (void)arg;
  while (pi_state < 1) {
    thread_yield();
  }
  pi_state = 2;
  pi_mtx.lock();
  pi_ok = 1;
  pi_mtx.unlock();
  pi_state = 3;
  for (;;) {
    scheduler.delay(10000);
  }
}

static void pi_med(void* arg) {
  (void)arg;
  while (pi_state < 2) {
    thread_yield();
  }
  while (pi_state < 3) {
    for (volatile uint32_t i = 0; i < 1000u; i++) {
    }
  }
  for (;;) {
    scheduler.delay(10000);
  }
}

static int64_t run_user_elf(const char* name, char* elf, char* elf_end,
                         int64_t expect_status) {
  size_t elf_len = static_cast<size_t>(reinterpret_cast<uintptr_t>(elf_end) -
                                       reinterpret_cast<uintptr_t>(elf));
  unsigned free_before = static_cast<unsigned>(pmm.free_count());
  Process* p = Process::create_elf(elf, elf_len);
  if (p == nullptr) {
    printf("proc_create_elf %s failed\n", name);
    for (;;) {
    }
  }
  size_t ni = 0;
  while (ni + 1 < sizeof(p->name) && name[ni] != '\0') {
    p->name[ni] = name[ni];
    ni++;
  }
  p->name[ni] = '\0';
  uint32_t pid = p->id;
  printf("proc %u (%s): entry %lx stack %lx (pmm %u free)\n", (unsigned)pid,
         name, (uint64_t)p->entry, (uint64_t)p->stack_top,
         (unsigned)pmm.free_count());

  printf("starting EL0 (%s)\n", name);
  int64_t status = Process::run(p);
  unsigned free_after = static_cast<unsigned>(pmm.free_count());
  printf("joined %u (%s) status %d (pmm %u free, was %u)\n", (unsigned)pid,
         name, (int)status, free_after, free_before);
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

static void rt_task(void* arg) {
  (void)arg;
  for (;;) {
    rt_wakeups++;
    {
      IrqSave lock;
      printf("rt wake %u (bg spun %u)\n", (unsigned)rt_wakeups,
             (unsigned)bg_loops);
    }

    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 100000000;
    syscall(SYS_THREAD_SLEEP, &ts, NULL);
  }
}

static void bg_task(void* arg) {
  (void)arg;
  for (;;) {
    bg_loops++;
    if ((bg_loops & 0xfffff) == 0) {
      syscall(SYS_THREAD_YIELD);
    }
  }
}

static void init_task(void* arg) {
  (void)arg;

  run_user_elf("hello", user_hello_elf, user_hello_elf_end, 0);
  run_user_elf("bye", user_bye_elf, user_bye_elf_end, 42);
  run_user_elf("fault", user_fault_elf, user_fault_elf_end, PROC_EXIT_FAULT);
  run_user_elf("fork", user_fork_elf, user_fork_elf_end, 0);
  run_user_elf("cow", user_cow_elf, user_cow_elf_end, 0);
  run_user_elf("mem", user_mem_elf, user_mem_elf_end, 0);
  run_user_elf("exec", user_exec_elf, user_exec_elf_end, 0);
  run_user_elf("fs", user_fs_elf, user_fs_elf_end, 0);
  run_user_elf("pipe", user_pipe_elf, user_pipe_elf_end, 0);
  run_user_elf("signal", user_signal_elf, user_signal_elf_end, 0);
  run_user_elf("sighandler", user_sighandler_elf, user_sighandler_elf_end, 0);
  run_user_elf("sigmask", user_sigmask_elf, user_sigmask_elf_end, 0);
  run_user_elf("sigstop", user_sigstop_elf, user_sigstop_elf_end, 0);
  run_user_elf("eventfd", user_eventfd_elf, user_eventfd_elf_end, 0);
  run_user_elf("timerfd", user_timerfd_elf, user_timerfd_elf_end, 0);
  run_user_elf("poll", user_poll_elf, user_poll_elf_end, 0);
  run_user_elf("select", user_select_elf, user_select_elf_end, 0);
  run_user_elf("epoll", user_epoll_elf, user_epoll_elf_end, 0);
  run_user_elf("sendfd", user_sendfd_elf, user_sendfd_elf_end, 0);
  uart.drain_rx();
  uart.queue_input("ok\n", 3);
  run_user_elf("console", user_console_elf, user_console_elf_end, 0);
  run_user_elf("argtest", user_argtest_elf, user_argtest_elf_end, 0);
  run_user_elf("libc_demo", user_libc_demo_elf, user_libc_demo_elf_end, 0);
  run_user_elf("shm_demo", user_shm_demo_elf, user_shm_demo_elf_end, 0);
  run_user_elf("thread_demo", user_thread_demo_elf, user_thread_demo_elf_end, 0);
  run_user_elf("dyn_demo", user_dyn_demo_elf, user_dyn_demo_elf_end, 0);
  run_user_elf("dyn_exec", user_dyn_exec_elf, user_dyn_exec_elf_end, 0);
  run_user_elf("libc_dyn", user_libc_dyn_elf, user_libc_dyn_elf_end, 0);

  printf("priority-inheritance mutex test\n");
  pi_state = 0;
  pi_ok = 0;
  if (kfailed(scheduler.create("pi_l", pi_low, nullptr, 20, stack_pi_l,
                               STACK_SIZE))) {
    printf("pi_l create failed\n");
    for (;;) {
    }
  }
  /* Init is prio 10; yielding would starve L (prio 20). Sleep so L runs. */
  while (pi_state < 1) {
    scheduler.delay(1);
  }
  if (kfailed(scheduler.create("pi_m", pi_med, nullptr, 10, stack_pi_m,
                               STACK_SIZE)) ||
      kfailed(scheduler.create("pi_h", pi_high, nullptr, 1, stack_pi_h,
                               STACK_SIZE))) {
    printf("pi_m/h create failed\n");
    for (;;) {
    }
  }
  while (pi_state < 3) {
    scheduler.delay(1);
  }
  if (!pi_ok) {
    printf("pi mutex FAIL\n");
    for (;;) {
    }
  }
  printf("pi mutex ok\n");

  printf("starting interactive shell (type help; exit to leave)\n");
  /*
   * Scripted smoke through the shell so QEMU bring-up still finishes.
   * For a typing session, comment out queue_input and run with
   * `qemu … -serial stdio`.
   */
  {
    const char script[] =
        "help\n"
        "ls /\n"
        "ls /dev\n"
        "ls /ramdisk\n"
        "mount /dev/ramdisk /ramdisk\n"
        "ls /ramdisk\n"
        "umount /ramdisk\n"
        "ls /ramdisk\n"
        "mount --bind /tmp /ramdisk\n"
        "ls /ramdisk\n"
        "umount /ramdisk\n"
        "mount -t tmpfs none /ramdisk\n"
        "mkdir /ramdisk/box\n"
        "ls /ramdisk\n"
        "umount /ramdisk\n"
        "exit\n";
    uart.drain_rx();
    // uart.queue_input(script, sizeof(script) - 1);
  }
  run_user_elf("shell", user_shell_elf, user_shell_elf_end, 0);

  if (kfailed(scheduler.create("rt", rt_task, nullptr, 1, stack_rt,
                               STACK_SIZE)) ||
      kfailed(scheduler.create("bg", bg_task, nullptr, 20, stack_bg,
                               STACK_SIZE))) {
    printf("thread_create failed\n");
    for (;;) {
    }
  }
  printf("threads + svc: sleep/yield/write\n");
  printf("starting RT scheduler workload\n");

  for (;;) {
    scheduler.delay(1000);
  }
}

/* C++26 forbids giving main C linkage; boot.S calls daveos_main. */
extern "C" int daveos_main(void) {
#ifndef __DAVECC_DAVEOS__
#error DaveOS kernel must be built with -target aarch64-unknown-daveos-davecc
#endif

  printf("Hello from DaveOS\n");

  const char* msg = "svc write ok\n";
  int64_t n = syscall(SYS_WRITE, 1, msg, strlen(msg));
  if (n < 0) {
    printf("SYS_WRITE failed\n");
    for (;;) {
    }
  }

  char* heap = static_cast<char*>(malloc(64));
  if (heap == nullptr) {
    printf("malloc failed\n");
    for (;;) {
    }
  }
  strcpy(heap, "heap ok via DaveCC malloc");
  printf("%s\n", heap);
  free(heap);
  printf("free ok\n");

  pmm.init();
  Vmm::init();
  UserImages::init();
  vfs.init();
  Process::init();
  printf("pmm: %u free / %u pages\n", (unsigned)pmm.free_count(),
         (unsigned)pmm.total_count());

  scheduler.init();
  if (!scheduler.create("init", init_task, nullptr, 10, stack_init,
                         STACK_SIZE)) {
    printf("init thread_create failed\n");
    for (;;) {
    }
  }

  timer.init();
  printf("starting scheduler (user procs + RT)\n");
  scheduler.start();
  return 0;
}
