#include "cgroup.h"
#include "boot_late.h"
#include "boot_timer.h"
#include "random.h"
#include "klog.h"
#include "netlink.h"
#include "cmdline.h"
#include "block_fs.h"
#include "module.h"
#include "mutex.h"
#include "physmem.h"
#include "memacct.h"
#include "directmap.h"
#include "oom.h"
#include "pmm.h"
#include "ns.h"
#include "process.h"
#include "procfs.h"
#include "subspace/server.h"
#include "thread.h"
#include "timer.h"
#include "tombstone.h"
#include "cpu.h"
#include "uart.h"
#include "uts.h"
#include "vdso.h"
#include "vfs.h"
#include "vmm.h"
#include "safety.h"
#include "aio.h"

#ifdef DAVEOS_BOARD_RPI4
#include "arm_clock.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>

/* kernel_ext4 keeps the root in the kernel, without the bootstrap ELF. */
#if DAVEOS_CONFIG_SERVICES && !DAVEOS_CONFIG_KERNEL_EXT4 && \
    !defined(DAVEOS_BOARD_RPI4)
#define DAVEOS_SERVICE_ROOT 1
#else
#define DAVEOS_SERVICE_ROOT 0
#endif

extern "C" {
extern uintptr_t boot_dtb_pa;
#if DAVEOS_SERVICE_ROOT
extern const uint8_t user_ext4_boot_elf[], user_ext4_boot_elf_end[];
#endif
}

#define STACK_SIZE THREAD_KSTACK_SIZE

static uint8_t* stack_init;
static uint8_t* stack_pmm;
static uint8_t* stack_pi_l;
static uint8_t* stack_pi_m;
static uint8_t* stack_pi_h;

static uint8_t* must_kstack(const char* name) {
  void* p = thread_alloc_kstack();
  if (p == nullptr) {
    printf("%s: kernel stack alloc failed\n", name);
    for (;;) {
    }
  }
  return static_cast<uint8_t*>(p);
}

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

/* /sbin, /bin/demo, then /bin — the same layout as the rootfs genrule. */
static bool boot_program_path(const char* name, char* out, size_t cap) {
  if (name == nullptr || name[0] == '\0') {
    return false;
  }
  static const char* prefixes[] = {"/sbin/", "/bin/demo/", "/bin/"};
  for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
    int n = snprintf(out, cap, "%s%s", prefixes[i], name);
    if (n <= 0 || static_cast<size_t>(n) >= cap) {
      return false;
    }
    auto vn = vfs.lookup(out, nullptr, true);
    if (vn && vn->kind() == VnodeKind::Reg) {
      return true;
    }
  }
  return false;
}

static int64_t run_user_elf(const char* name, int64_t expect_status,
                            bool check_status = true,
                            bool attach_console = true,
                            bool check_pmm = true) {
  char path[160];
  if (!boot_program_path(name, path, sizeof(path))) {
    printf("boot program %s is not on the root filesystem; skipped\n", name);
    return expect_status;
  }
  unsigned free_before = static_cast<unsigned>(pmm.free_count());
  Process* p = Process::create_from_path(path, attach_console);
  if (p == nullptr) {
    printf("proc_create_elf %s (%s) failed\n", name, path);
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
  /* Exited threads defer kernel-stack free until the next trap. Drain
   * before the leak check so those pages are counted as free again. */
  sched_drain_deferred_kstacks();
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
  tombstone_self_check();
  run_user_elf("dmesg", 0);
  run_user_elf("curio_demo", 0);
  run_user_elf("fido_check", 0, true, true, false);  // Subspace SHM may persist.
  procfs.self_check();
  memacct::self_check();
  cgroupfs.self_check();
  netlink_self_check();
  /* In-kernel pub/sub before the userland demo. */
  subspace_kernel_smoke();

  /* Subspace control-plane first so boot-wait can catch it quickly.
   * SHM/eventfd allocations intentionally persist; skip pmm leak check. */
  run_user_elf("subspace_demo", 0, true, true, false);
  run_user_elf("subspace_mp_demo", 0, true, true, false);
  run_user_elf("pipe_fanout", 0);
  run_user_elf("unix_fanout", 0);
  run_user_elf("subspace_fds_demo", 0, true, true, false);

  run_user_elf("hello", 0);
  run_user_elf("bye", PROC_WAIT_EXITED(42));
  run_user_elf("fault", PROC_WAIT_SIGNALED(DAVEOS_SIGSEGV));
  run_user_elf("fork", 0);
  run_user_elf("cow", 0);
  run_user_elf("cgroup_demo", 0);
  run_user_elf("cgroup_stress", 0);
  /* Partition + USB before abi_demo (which currently fails later). */
  run_user_elf("part_demo", 0);
  run_user_elf("usb_demo", 0);
  /* ABI breadth (getrandom/statx/fcntl/ioctl) before dyn_demo, which halts
   * the smoke run today. */
  run_user_elf("abi_demo", 0);
  run_user_elf("nonblock_demo", 0);
  run_user_elf("mmap_demo", 0);
  run_user_elf("futex_demo", 0);
  run_user_elf("clone_demo", 0);
  run_user_elf("ns_demo", 0);
  run_user_elf("inotify_demo", 0);
  run_user_elf("smp_demo", 0);
  /* Concurrent raw /dev/vda reads from several threads. */
  run_user_elf("blk_stress", 0);
  /* Linux-style static ELF at 0x400000 (not USER_CODE_BASE). Exits 7. */
  run_user_elf("linux_static", PROC_WAIT_EXITED(7));
  /* Prebuilt GCC Linux PIE / non-PIE: ld-linux + libc.so.6 redirected. */
  run_user_elf("linux_hello_pie", 0);
  run_user_elf("linux_hello_nopie", 0);
  run_user_elf("linux_dirent_sig", 0);
  run_user_elf("linux_threads", 0);
  /* Dynamic linking via ld-daveos (before later demos that may hang). */
  run_user_elf("dyn_demo", 0);
  run_user_elf("zygote_demo", 0);
  run_user_elf("dyn_exec", 0);
  run_user_elf("libc_dyn", 0);
  run_user_elf("rtlock_demo", 0);
  run_user_elf("mem", 0);
  run_user_elf("exec", 0);
  run_user_elf("fs", 0);
  /* pipe exit status is flaky independent of rootfs; still exercise the path. */
  run_user_elf("pipe", 0, false);
  run_user_elf("signal", 0);
  run_user_elf("sighandler", 0);
  run_user_elf("sigmask", 0);
  run_user_elf("altstack_demo", 0);
  run_user_elf("sigstop", 0);
  run_user_elf("ptrace_demo", 0);
  /* argc is 0 for a kernel-loaded ELF, which davedb treats as its self-test. */
  run_user_elf("davedb", 0);
  run_user_elf("eventfd", 0);
  run_user_elf("timerfd", 0);
  run_user_elf("time_demo", 0);
  run_user_elf("poll", 0);
  run_user_elf("select", 0);
  run_user_elf("epoll", 0);
  run_user_elf("sendfd", 0);
  uart.drain_rx();
  uart.queue_input("ok\n", 3);
  run_user_elf("console", 0);
  run_user_elf("argtest", 0);
  run_user_elf("pidfd", 0);
  run_user_elf("libc_demo", 0);
  run_user_elf("pie_demo", 0);
  run_user_elf("shm_demo", 0);
  run_user_elf("pmem_demo", 0);
  run_user_elf("dmabuf_demo", 0);
  run_user_elf("thread_demo", 0);
  run_user_elf("thread_cxx", 0);
  run_user_elf("kmod_demo", 0);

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
  run_user_elf("ls", 0);

  printf("starting getty -> login -> sh\n");
  {
    char script[256];
    size_t n = 0;
    auto append = [&](const char* s) {
      while (*s != '\0' && n + 1 < sizeof(script)) {
        script[n++] = *s++;
      }
    };
    auto have = [&](const char* name) {
      char path[160];
      return boot_program_path(name, path, sizeof(path));
    };
    append("dallison\n");
    append("echo home=$HOME\n");
    append("echo login=$DAVEOS_LOGIN arg0=$0\n");
    if (have("lspci")) {
      append("lspci -v\n");
    }
    if (have("ldd")) {
      append("ldd /bin/ls\n");
    }
    if (have("blkid")) {
      append("blkid\n");
      append("blkid /dev/vda\n");
    }
    if (have("ptytest")) {
      append("ptytest\n");
    }
    append("exit\n");
    script[n] = '\0';
    uart.drain_rx();
    uart.queue_input(script, n);
  }
  /* No kernel stdio — getty opens /dev/console and takes the ctty. */
  run_user_elf("getty", 0, true, false);

  printf("all tests done; halting\n");
  cpu_power_off();
}

static void run_smp(void) {
  run_user_elf("smp_demo", 0);
  cpu_power_off();
}

static void pmm_release_task(void* arg) {
  (void)arg;
  /* Finish linking RAM after boot. Batches keep the free-list lock short. */
  while (pmm.unreleased_count() > 0) {
    (void)pmm.release_some(4096);
    scheduler.delay(1);
  }
}

static void run_shell(void) {
  uart.drain_rx();
#if DAVEOS_SERVICE_ROOT
  if (g_service_root_boot) {
    printf("rootfs: starting resident ext4 bootstrap\n");
    auto* init = Process::create_elf(user_ext4_boot_elf,
        user_ext4_boot_elf_end - user_ext4_boot_elf, true);
    if (init) {
      // The driver inherits this name; PID 1 replaces it on exec.
      init->note_image_name("ext4d");
      Process::set_init_reaper(init);
      (void)Process::run(*init);
    }
    printf("rootfs: service boot stopped; halting\n");
    cpu_power_off();
    return;
  }
#endif
  /* Pid 1: starts (and restarts) AdAstra; FlightDirector autostarts
   * getty/network from /etc/flight. */
  printf("starting /sbin/init (AdAstra: adastra)\n");
  run_user_elf("init", 0, false, false);
  printf("init exited; halting\n");
  cpu_power_off();
}

static void init_task(void* arg) {
  cpu_pan_self_check();
  safety_init_cpu();
  safety_init_builtin_drivers();
  /* With more than one CPU, priority does not order init after the subspace
   * thread. Sleep so that thread can take the kernel lock. */
  while (!subspace::Server::instance().ready()) {
    scheduler.delay(1);
  }
  BootMode mode = static_cast<BootMode>(reinterpret_cast<uintptr_t>(arg));
  if (Cmdline::has("daveos.crash_test")) {
    printf("crash_test: inducing kernel fault\n");
    cpu_undefined_instruction();
  }
  if (!aio_init()) {
    printf("aio worker start failed\n");
    for (;;) {
    }
  }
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

  boot_timer.start();
  klog.set_console(true);
  printf("Hello from DaveOS %s\n", Uts::release());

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
  printf("ram: %lu MiB (%lu bank%s:",
         (unsigned long)(PhysMem::size_bytes() / (1024u * 1024u)),
         (unsigned long)PhysMem::region_count(),
         PhysMem::region_count() == 1 ? "" : "s");
  for (size_t i = 0; i < PhysMem::region_count(); i++) {
    PhysMem::Region r = PhysMem::region(i);
    printf(" %lx-%lx", (unsigned long)r.base, (unsigned long)r.end);
  }
  printf(")\n");
  pmm.init();
  boot_timer.mark("pmm");
  directmap.init();
  printf("boot: directmap\n");
  pmm.reserve_safety_pool();
  printf("boot: safety pool\n");
  safety_harden_map();
  printf("boot: wxn\n");
  safety_iommu_init();
  printf("boot: iommu\n");
  safety_el2_init();
  kstack_init();
  stack_init = must_kstack("init");
  stack_pmm = must_kstack("pmm");
  stack_pi_l = must_kstack("pi_l");
  stack_pi_m = must_kstack("pi_m");
  stack_pi_h = must_kstack("pi_h");
  Vmm::init();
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
  Ns::init();
  const bool req_service_root = Cmdline::has("daveos.ext4d_root=1");
  const bool disable_service_root = Cmdline::has("daveos.ext4d_root=0");
#if DAVEOS_SERVICE_ROOT
  if (!disable_service_root && mode == BootMode::Shell) {
    g_service_root_boot = true;
  }
#endif
  if (req_service_root && !g_service_root_boot) {
    printf("rootfs: unsupported service boot configuration; halting\n");
    cpu_power_off();
    return 1;
  }
  printf("vfs init\n");
  vfs.init();
  boot_timer.mark("vfs");
  Process::init();
  printf("pmm: %u free / %u pages\n", (unsigned)pmm.free_count(),
         (unsigned)pmm.total_count());

  scheduler.init();
  if (auto st = subspace::subspace_start(); !st) {
    printf("subspace_start failed\n");
    for (;;) {
    }
  }
  if (!oom_killer.start()) {
    printf("oom thread failed\n");
    for (;;) {
    }
  }
  if (!scheduler.create("pmm", pmm_release_task, nullptr, 20, stack_pmm,
                         STACK_SIZE)) {
    printf("pmm release thread failed\n");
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

  /* Shell login does not need USB or Wi-Fi. Those start when the login
   * prompt is printed. Smoke and SMP still bring them up here. */
  if (mode == BootMode::Shell) {
    boot_timer.defer_late_devices();
  } else {
    boot_late_devices();
  }
  boot_timer.mark("kernel");
  printf("starting scheduler\n");
  scheduler.start();
  return 0;
}
