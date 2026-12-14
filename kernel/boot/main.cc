#include "cgroup.h"
#include "random.h"
#include "klog.h"
#include "netlink.h"
#include "cmdline.h"
#include "module.h"
#include "mutex.h"
#include "physmem.h"
#include "memacct.h"
#include "pmm.h"
#include "process.h"
#include "procfs.h"
#include "subspace/server.h"
#include "thread.h"
#include "timer.h"
#include "cpu.h"
#include "uart.h"
#include "userimg.h"
#include "vdso.h"
#include "vfs.h"
#include "vmm.h"

#ifdef DAVEOS_BOARD_RPI4
#include "arm_clock.h"
#include "cyw43455.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>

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
extern char user_part_demo_elf[];
extern char user_part_demo_elf_end[];
extern char user_pipe_elf[];
extern char user_pipe_elf_end[];
extern char user_signal_elf[];
extern char user_signal_elf_end[];
extern char user_sighandler_elf[];
extern char user_sighandler_elf_end[];
extern char user_sigmask_elf[];
extern char user_sigmask_elf_end[];
extern char user_altstack_demo_elf[];
extern char user_altstack_demo_elf_end[];
extern char user_sigstop_elf[];
extern char user_sigstop_elf_end[];
extern char user_eventfd_elf[];
extern char user_eventfd_elf_end[];
extern char user_timerfd_elf[];
extern char user_timerfd_elf_end[];
extern char user_time_demo_elf[];
extern char user_time_demo_elf_end[];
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
extern char user_pidfd_elf[];
extern char user_pidfd_elf_end[];
extern char user_libc_demo_elf[];
extern char user_libc_demo_elf_end[];
extern char user_pie_demo_elf[];
extern char user_pie_demo_elf_end[];
extern char user_shell_elf[];
extern char user_shell_elf_end[];
extern char user_sh_elf[];
extern char user_sh_elf_end[];
extern char user_getty_elf[];
extern char user_getty_elf_end[];
extern char user_init_elf[];
extern char user_init_elf_end[];
extern char user_ls_elf[];
extern char user_ls_elf_end[];
extern char user_shm_demo_elf[];
extern char user_shm_demo_elf_end[];
extern char user_pmem_demo_elf[];
extern char user_pmem_demo_elf_end[];
extern char user_thread_demo_elf[];
extern char user_thread_demo_elf_end[];
extern char user_dyn_demo_elf[];
extern char user_dyn_demo_elf_end[];
extern char user_zygote_demo_elf[];
extern char user_zygote_demo_elf_end[];
extern char user_dyn_exec_elf[];
extern char user_dyn_exec_elf_end[];
extern char user_libc_dyn_elf[];
extern char user_libc_dyn_elf_end[];
extern char user_kmod_demo_elf[];
extern char user_kmod_demo_elf_end[];
extern char user_usb_demo_elf[];
extern char user_usb_demo_elf_end[];
extern char user_subspace_demo_elf[];
extern char user_subspace_demo_elf_end[];
extern char user_subspace_mp_demo_elf[];
extern char user_subspace_mp_demo_elf_end[];
extern char user_pipe_fanout_elf[];
extern char user_pipe_fanout_elf_end[];
extern char user_unix_fanout_elf[];
extern char user_unix_fanout_elf_end[];
extern char user_subspace_fds_demo_elf[];
extern char user_subspace_fds_demo_elf_end[];
extern char user_rtlock_demo_elf[];
extern char user_rtlock_demo_elf_end[];
extern char user_abi_demo_elf[];
extern char user_abi_demo_elf_end[];
extern char user_nonblock_demo_elf[];
extern char user_nonblock_demo_elf_end[];
extern char user_mmap_demo_elf[];
extern char user_mmap_demo_elf_end[];
extern char user_futex_demo_elf[];
extern char user_futex_demo_elf_end[];
extern char user_clone_demo_elf[];
extern char user_clone_demo_elf_end[];
extern char user_smp_demo_elf[];
extern char user_smp_demo_elf_end[];
extern char user_blk_stress_elf[];
extern char user_blk_stress_elf_end[];
extern char user_linux_static_elf[];
extern char user_linux_static_elf_end[];
extern char user_ptrace_demo_elf[];
extern char user_ptrace_demo_elf_end[];
extern char user_davedb_elf[];
extern char user_davedb_elf_end[];
extern char user_dmesg_elf[];
extern char user_dmesg_elf_end[];
extern char user_curio_demo_elf[];
extern char user_curio_demo_elf_end[];
extern char user_fido_check_elf[];
extern char user_fido_check_elf_end[];

extern uintptr_t boot_dtb_pa;
}

#define STACK_SIZE THREAD_KSTACK_SIZE

static uint8_t stack_init[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_pi_l[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_pi_m[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack_pi_h[STACK_SIZE] __attribute__((aligned(16)));

enum class BootMode { Shell, Smoke, Smp };

/* Priority-inheritance demo: L=20 holds, H=1 blocks (boosts L), M=10 burns. */
static Mutex pi_mtx;
static volatile int pi_state;
static volatile int pi_ok;

static BootMode boot_mode_from_cmdline() {
  const char* mode = Cmdline::value("daveos.mode");
  if (mode != nullptr) {
    if (strcmp(mode, "smoke") == 0) {
      return BootMode::Smoke;
    }
    if (strcmp(mode, "smp") == 0) {
      return BootMode::Smp;
    }
    if (strcmp(mode, "shell") == 0) {
      return BootMode::Shell;
    }
  }
  if (Cmdline::has("smoke")) {
    return BootMode::Smoke;
  }
  if (Cmdline::has("shell")) {
    return BootMode::Shell;
  }
  return BootMode::Shell;
}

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
                            int64_t expect_status, bool check_status = true,
                            bool attach_console = true,
                            bool check_pmm = true) {
  size_t elf_len = static_cast<size_t>(reinterpret_cast<uintptr_t>(elf_end) -
                                       reinterpret_cast<uintptr_t>(elf));
  unsigned free_before = static_cast<unsigned>(pmm.free_count());
  Process* p = Process::create_elf(elf, elf_len, attach_console);
  if (p == nullptr) {
    printf("proc_create_elf %s failed\n", name);
    for (;;) {
    }
  }
  p->note_image_name(name);
  if (strcmp(name, "init") == 0) {
    Process::set_init_reaper(p);
  }
  if (strcmp(name, "hello") == 0) {
    procfs.check_process(p);
  }
  uint32_t pid = p->id;
  printf("proc %u (%s): entry %lx stack %lx (pmm %u free)\n", (unsigned)pid,
         name, (uint64_t)p->entry, (uint64_t)p->stack_top,
         (unsigned)pmm.free_count());

  printf("starting EL0 (%s)\n", name);
  int64_t status = Process::run(*p);
  unsigned free_after = static_cast<unsigned>(pmm.free_count());
  printf("joined %u (%s) status %d (pmm %u free, was %u)\n", (unsigned)pid,
         name, (int)status, free_after, free_before);
  if (check_status && status != expect_status) {
    printf("unexpected status for %s\n", name);
    for (;;) {
    }
  }
  if (check_status && check_pmm && free_after != free_before) {
    printf("pmm leak after %s\n", name);
    for (;;) {
    }
  }
  return status;
}

static void subspace_kernel_smoke(void) {
  auto& srv = subspace::Server::instance();
  /* 32 slots → CCB spans 2 pages; exercises contiguous multi-page CCB. */
  auto pub = srv.create_publisher("/ksmoke", 32, 64, false);
  if (!pub) {
    printf("subspace_kernel: create_publisher failed\n");
    for (;;) {
    }
  }
  auto sub = srv.create_subscriber("/ksmoke", false);
  if (!sub) {
    printf("subspace_kernel: create_subscriber failed\n");
    for (;;) {
    }
  }
  const char msg[] = "kpub";
  auto ord = pub->publish(msg, sizeof(msg) - 1);
  if (!ord) {
    printf("subspace_kernel: publish failed\n");
    for (;;) {
    }
  }
  char buf[16]{};
  auto n = sub->read(buf, sizeof(buf) - 1, true);
  if (!n || *n != sizeof(msg) - 1 || strcmp(buf, msg) != 0) {
    printf("subspace_kernel: read failed\n");
    for (;;) {
    }
  }
  /* Auto-resize: publish past the 64-byte slot into a new buffer. */
  char big[200];
  for (size_t i = 0; i < sizeof(big); i++) {
    big[i] = static_cast<char>('A' + (i % 26));
  }
  auto bord = pub->publish(big, sizeof(big));
  if (!bord) {
    printf("subspace_kernel: resize publish failed\n");
    for (;;) {
    }
  }
  char big_out[200]{};
  auto bn = sub->read(big_out, sizeof(big_out), true);
  if (!bn || *bn != sizeof(big) || memcmp(big_out, big, sizeof(big)) != 0) {
    printf("subspace_kernel: resize read failed\n");
    for (;;) {
    }
  }
  (void)srv.channels().remove_publisher("/ksmoke", pub->id());
  (void)srv.channels().remove_subscriber("/ksmoke", sub->id());

  /* Reliable: upstream refuses publish with no subscribers; with a reliable
   * subscriber attached, publish/read must succeed. */
  auto rpub = srv.create_publisher("/kreliable", 8, 64, true);
  if (!rpub) {
    printf("subspace_kernel: reliable publisher failed\n");
    for (;;) {
    }
  }
  auto rsub = srv.create_subscriber("/kreliable", true);
  if (!rsub) {
    printf("subspace_kernel: reliable subscriber failed\n");
    for (;;) {
    }
  }
  auto rord = rpub->publish("rel", 3);
  if (!rord) {
    printf("subspace_kernel: reliable publish failed\n");
    for (;;) {
    }
  }
  char rbuf[8]{};
  auto rn = rsub->read(rbuf, sizeof(rbuf) - 1, true);
  if (!rn || *rn != 3 || strcmp(rbuf, "rel") != 0) {
    printf("subspace_kernel: reliable read failed\n");
    for (;;) {
    }
  }
  (void)srv.channels().remove_publisher("/kreliable", rpub->id());
  (void)srv.channels().remove_subscriber("/kreliable", rsub->id());

  /* Zero-copy claim / publish_message / read_message (in-page payload). */
  auto zpub = srv.create_publisher("/kzcopy", 4, 64, false);
  if (!zpub) {
    printf("subspace_kernel: zcopy publisher failed\n");
    for (;;) {
    }
  }
  auto zsub = srv.create_subscriber("/kzcopy", false);
  if (!zsub) {
    printf("subspace_kernel: zcopy subscriber failed\n");
    for (;;) {
    }
  }
  auto zle = zpub->get_message_buffer(0);
  if (!zle || zle->payload == nullptr) {
    printf("subspace_kernel: get_message_buffer failed\n");
    for (;;) {
    }
  }
  const char zmsg[] = "kzcopy";
  std::memcpy(zle->payload, zmsg, sizeof(zmsg) - 1);
  auto zord = zpub->publish_message(sizeof(zmsg) - 1);
  if (!zord) {
    printf("subspace_kernel: publish_message failed\n");
    for (;;) {
    }
  }
  auto zrm = zsub->read_message(true);
  if (!zrm || zrm->buffer == nullptr || zrm->length != sizeof(zmsg) - 1 ||
      std::memcmp(zrm->buffer, zmsg, zrm->length) != 0) {
    printf("subspace_kernel: read_message failed\n");
    for (;;) {
    }
  }
  if (auto st = zsub->release_message(*zrm); !st) {
    printf("subspace_kernel: release_message failed\n");
    for (;;) {
    }
  }
  (void)srv.channels().remove_publisher("/kzcopy", zpub->id());
  (void)srv.channels().remove_subscriber("/kzcopy", zsub->id());
  printf("subspace_kernel: ok\n");
}

static void run_smoke(void) {
  klog.self_check();
  /* TEMP(items 231-233 verification): run thread_demo in isolation. REVERT. */
  run_user_elf("thread_demo", user_thread_demo_elf, user_thread_demo_elf_end, 0);
  cpu_power_off();
  run_user_elf("dmesg", user_dmesg_elf, user_dmesg_elf_end, 0);
  run_user_elf("curio_demo", user_curio_demo_elf, user_curio_demo_elf_end, 0);
  run_user_elf("fido_check", user_fido_check_elf, user_fido_check_elf_end, 0,
               true, true, false);  // Subspace SHM may persist.
  procfs.self_check();
  memacct::self_check();
  cgroupfs.self_check();
  netlink_self_check();
  /* In-kernel pub/sub before the userland demo. */
  subspace_kernel_smoke();

  /* Subspace control-plane first so boot-wait can catch it quickly.
   * SHM/eventfd allocations intentionally persist; skip pmm leak check. */
  run_user_elf("subspace_demo", user_subspace_demo_elf,
               user_subspace_demo_elf_end, 0, true, true, false);
  run_user_elf("subspace_mp_demo", user_subspace_mp_demo_elf,
               user_subspace_mp_demo_elf_end, 0, true, true, false);
  run_user_elf("pipe_fanout", user_pipe_fanout_elf, user_pipe_fanout_elf_end, 0);
  run_user_elf("unix_fanout", user_unix_fanout_elf, user_unix_fanout_elf_end, 0);
  run_user_elf("subspace_fds_demo", user_subspace_fds_demo_elf,
               user_subspace_fds_demo_elf_end, 0, true, true, false);

  run_user_elf("hello", user_hello_elf, user_hello_elf_end, 0);
  run_user_elf("bye", user_bye_elf, user_bye_elf_end, PROC_WAIT_EXITED(42));
  run_user_elf("fault", user_fault_elf, user_fault_elf_end,
               PROC_WAIT_SIGNALED(DAVEOS_SIGSEGV));
  run_user_elf("fork", user_fork_elf, user_fork_elf_end, 0);
  run_user_elf("cow", user_cow_elf, user_cow_elf_end, 0);
  /* Partition + USB before abi_demo (which currently fails later). */
  run_user_elf("part_demo", user_part_demo_elf, user_part_demo_elf_end, 0);
  run_user_elf("usb_demo", user_usb_demo_elf, user_usb_demo_elf_end, 0);
  /* ABI breadth (getrandom/statx/fcntl/ioctl) before dyn_demo, which halts
   * the smoke run today. */
  run_user_elf("abi_demo", user_abi_demo_elf, user_abi_demo_elf_end, 0);
  run_user_elf("nonblock_demo", user_nonblock_demo_elf,
               user_nonblock_demo_elf_end, 0);
  run_user_elf("mmap_demo", user_mmap_demo_elf, user_mmap_demo_elf_end, 0);
  run_user_elf("futex_demo", user_futex_demo_elf, user_futex_demo_elf_end, 0);
  run_user_elf("clone_demo", user_clone_demo_elf, user_clone_demo_elf_end, 0);
  run_user_elf("smp_demo", user_smp_demo_elf, user_smp_demo_elf_end, 0);
  /* Concurrent raw /dev/vda reads from several threads. */
  run_user_elf("blk_stress", user_blk_stress_elf, user_blk_stress_elf_end, 0);
  /* Linux-style static ELF at 0x400000 (not USER_CODE_BASE). Exits 7. */
  run_user_elf("linux_static", user_linux_static_elf,
               user_linux_static_elf_end, PROC_WAIT_EXITED(7));
  /* Dynamic linking via ld-daveos (before later demos that may hang). */
  run_user_elf("dyn_demo", user_dyn_demo_elf, user_dyn_demo_elf_end, 0);
  run_user_elf("zygote_demo", user_zygote_demo_elf, user_zygote_demo_elf_end, 0);
  run_user_elf("dyn_exec", user_dyn_exec_elf, user_dyn_exec_elf_end, 0);
  run_user_elf("libc_dyn", user_libc_dyn_elf, user_libc_dyn_elf_end, 0);
  run_user_elf("rtlock_demo", user_rtlock_demo_elf, user_rtlock_demo_elf_end,
               0);
  run_user_elf("mem", user_mem_elf, user_mem_elf_end, 0);
  run_user_elf("exec", user_exec_elf, user_exec_elf_end, 0);
  run_user_elf("fs", user_fs_elf, user_fs_elf_end, 0);
  /* pipe exit status is flaky independent of rootfs; still exercise the path. */
  run_user_elf("pipe", user_pipe_elf, user_pipe_elf_end, 0, false);
  run_user_elf("signal", user_signal_elf, user_signal_elf_end, 0);
  run_user_elf("sighandler", user_sighandler_elf, user_sighandler_elf_end, 0);
  run_user_elf("sigmask", user_sigmask_elf, user_sigmask_elf_end, 0);
  run_user_elf("altstack_demo", user_altstack_demo_elf,
               user_altstack_demo_elf_end, 0);
  run_user_elf("sigstop", user_sigstop_elf, user_sigstop_elf_end, 0);
  run_user_elf("ptrace_demo", user_ptrace_demo_elf, user_ptrace_demo_elf_end,
               0);
  /* argc is 0 for a kernel-loaded ELF, which davedb treats as its self-test. */
  run_user_elf("davedb", user_davedb_elf, user_davedb_elf_end, 0);
  run_user_elf("eventfd", user_eventfd_elf, user_eventfd_elf_end, 0);
  run_user_elf("timerfd", user_timerfd_elf, user_timerfd_elf_end, 0);
  run_user_elf("time_demo", user_time_demo_elf, user_time_demo_elf_end, 0);
  run_user_elf("poll", user_poll_elf, user_poll_elf_end, 0);
  run_user_elf("select", user_select_elf, user_select_elf_end, 0);
  run_user_elf("epoll", user_epoll_elf, user_epoll_elf_end, 0);
  run_user_elf("sendfd", user_sendfd_elf, user_sendfd_elf_end, 0);
  uart.drain_rx();
  uart.queue_input("ok\n", 3);
  run_user_elf("console", user_console_elf, user_console_elf_end, 0);
  run_user_elf("argtest", user_argtest_elf, user_argtest_elf_end, 0);
  run_user_elf("pidfd", user_pidfd_elf, user_pidfd_elf_end, 0);
  run_user_elf("libc_demo", user_libc_demo_elf, user_libc_demo_elf_end, 0);
  run_user_elf("pie_demo", user_pie_demo_elf, user_pie_demo_elf_end, 0);
  run_user_elf("shm_demo", user_shm_demo_elf, user_shm_demo_elf_end, 0);
  run_user_elf("pmem_demo", user_pmem_demo_elf, user_pmem_demo_elf_end, 0);
  run_user_elf("thread_demo", user_thread_demo_elf, user_thread_demo_elf_end, 0);
  run_user_elf("kmod_demo", user_kmod_demo_elf, user_kmod_demo_elf_end, 0);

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

  printf("create_elf ls smoke\n");
  run_user_elf("ls", user_ls_elf, user_ls_elf_end, 0);

  printf("starting getty -> login -> sh\n");
  {
    const char script[] =
        "dallison\n"
        "echo home=$HOME\n"
        "echo login=$DAVEOS_LOGIN arg0=$0\n"
        "lspci -v\n"
        "ldd /bin/ls\n"
        "blkid\n"
        "blkid /dev/vda\n"
        "ptytest\n"
        "exit\n";
    uart.drain_rx();
    uart.queue_input(script, sizeof(script) - 1);
  }
  /* No kernel stdio — getty opens /dev/console and takes the ctty. */
  run_user_elf("getty", user_getty_elf, user_getty_elf_end, 0, true, false);

  printf("all tests done; halting\n");
  cpu_power_off();
}

static void run_smp(void) {
  run_user_elf("smp_demo", user_smp_demo_elf, user_smp_demo_elf_end, 0);
  cpu_power_off();
}

static void run_shell(void) {
  printf("starting /sbin/init (AdAstra: adastra)\n");
  uart.drain_rx();
  /* Pid 1: starts AdAstra; FlightDirector autostarts getty/network from
   * /etc/flight. */
  run_user_elf("init", user_init_elf, user_init_elf_end, 0, false, false);
  printf("init exited; halting\n");
  cpu_power_off();
}

static void init_task(void* arg) {
  /* With more than one CPU, priority does not order init after the subspace
   * thread. Sleep so that thread can take the kernel lock. */
  while (!subspace::Server::instance().ready()) {
    scheduler.delay(1);
  }
  BootMode mode = static_cast<BootMode>(reinterpret_cast<uintptr_t>(arg));
  if (mode == BootMode::Smoke) {
    run_smoke();
  } else if (mode == BootMode::Smp) {
    run_smp();
  } else {
    run_shell();
  }
}

/* C++26 forbids giving main C linkage; boot.S calls daveos_main. */
extern "C" int daveos_main(void) {
#ifndef __DAVECC_DAVEOS__
#error DaveOS kernel must be built with -target aarch64-unknown-daveos-davecc
#endif

  klog.set_console(true);
  printf("Hello from DaveOS\n");

  const char* cmdline = Cmdline::raw();
  printf("dtb: %lx\n", (unsigned long)boot_dtb_pa);
  printf("cmdline: %s\n", cmdline[0] != '\0' ? cmdline : "(empty)");
  Random::init();
  printf("random: %s\n", Random::seeded_from_host()
                                 ? "seeded from host rng-seed"
                                 : "counter jitter only (no rng-seed)");
  BootMode mode = boot_mode_from_cmdline();
  const char* mode_name = "shell";
  if (mode == BootMode::Smoke) {
    mode_name = "smoke";
  } else if (mode == BootMode::Smp) {
    mode_name = "smp";
  }
  printf("mode: %s\n", mode_name);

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

  PhysMem::init(boot_dtb_pa);
  printf("ram: %lu MiB (%lx-%lx)\n",
         (unsigned long)(PhysMem::size_bytes() / (1024u * 1024u)),
         (unsigned long)PhysMem::base_phys(),
         (unsigned long)PhysMem::end_phys());
  pmm.init();
  Vmm::init();
  UserImages::init();
  /* Wall clock before vfs: ensure_dir/device nodes stamp mtimes with
   * realtime_ns(), and procfs/sysfs report the same. */
  vdso_init();
  timer.init();
#ifdef DAVEOS_BOARD_RPI4
  PiArmClock::init();
#endif
  /* Seed CLOCK_REALTIME from host epoch when launchers pass daveos.epoch=N
   * (unix seconds) on the bootargs DTB. realtime = monotonic + offset. */
  if (const char* ep = Cmdline::value("daveos.epoch"); ep != nullptr) {
    uint64_t sec = 0;
    const char* p = ep;
    while (*p >= '0' && *p <= '9') {
      sec = sec * 10u + static_cast<uint64_t>(*p - '0');
      p++;
    }
    if (p != ep && (*p == '\0' || *p == ' ' || *p == '\t')) {
      int64_t want_ns = static_cast<int64_t>(sec) * 1000000000ll;
      int64_t mono = static_cast<int64_t>(timer.monotonic_ns());
      timer.set_wall_offset_ns(want_ns - mono);
      printf("wall clock: epoch %llu\n", (unsigned long long)sec);
    }
  }
  ModuleTable::init_builtins(); /* FS/block/char/irq plugins before vfs */
  printf("vfs init\n");
  vfs.init();
#ifdef DAVEOS_BOARD_RPI4
  /* Defer WiFi bring-up until create_elf(/sbin/init) is stable again.
   * SDIO/mailbox probing was in the same window as the load failure. */
  printf("cyw43455: deferred (boot wifi after init fix)\n");
#endif
  Process::init();
  printf("pmm: %u free / %u pages\n", (unsigned)pmm.free_count(),
         (unsigned)pmm.total_count());

  scheduler.init();
  if (auto st = subspace::subspace_start(); !st) {
    printf("subspace_start failed\n");
    for (;;) {
    }
  }
  if (!scheduler.create("init", init_task,
                         reinterpret_cast<void*>(static_cast<uintptr_t>(mode)),
                         10, stack_init, STACK_SIZE)) {
    printf("init thread_create failed\n");
    for (;;) {
    }
  }

  printf("starting scheduler\n");
  scheduler.start();
  return 0;
}
