/*
 * Regression tests for Critical memory-overwrite findings C1-C5 (safety.md),
 * run with kernel heap redzones and freed-block poisoning enabled.
 */

#include "channel_ops.h"
#include "subspace.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

int fail(const char* name, const char* msg) {
  fprintf(stderr, "FAIL %s: %s (errno=%d)\n", name, msg, errno);
  return 1;
}

/* C1: Tamper with slot->id in a subscribed channel CCB, then publish/read. */
int test_c1_subspace_slot_id() {
  SubspaceClient cli{};
  if (!subspace_client_init(&cli, nullptr)) {
    return fail("C1", "subspace_client_init failed");
  }
  SubspacePublisher pub{};
  if (!subspace_create_publisher(&cli, "/safety_c1", 8, 256, false, &pub)) {
    subspace_client_close(&cli);
    return fail("C1", "subspace_create_publisher failed");
  }
  SubspaceSubscriber sub{};
  if (!subspace_create_subscriber(&cli, "/safety_c1", false, &sub)) {
    subspace_publisher_close(&pub);
    subspace_client_close(&cli);
    return fail("C1", "subspace_create_subscriber failed");
  }
  /* First get_message_buffer maps the CCB; corrupt every slot->id after. */
  SubspacePublisherSlot slot{};
  if (!subspace_get_message_buffer(&pub, 64, &slot) || slot.buffer == nullptr) {
    subspace_subscriber_close(&sub);
    subspace_publisher_close(&pub);
    subspace_client_close(&cli);
    return fail("C1", "subspace_get_message_buffer failed");
  }
  auto* ccb = static_cast<subspace::ChannelControlBlock*>(pub.ccb);
  for (int i = 0; i < ccb->num_slots; ++i) {
    ccb->slots[i].id = 0x1000000 + i;
  }
  memcpy(slot.buffer, "c1-ok", 6);
  if (subspace_publish_message(&pub, 6) == 0) {
    subspace_subscriber_close(&sub);
    subspace_publisher_close(&pub);
    subspace_client_close(&cli);
    return fail("C1", "subspace_publish_message failed after slot->id tamper");
  }
  SubspaceMessage msg{};
  if (!subspace_read_message(&sub, &msg, false) || msg.length != 6 ||
      memcmp(msg.buffer, "c1-ok", 6) != 0) {
    subspace_subscriber_close(&sub);
    subspace_publisher_close(&pub);
    subspace_client_close(&cli);
    return fail("C1", "subspace_read_message mismatch after slot->id tamper");
  }
  subspace_release_message(&sub, &msg);
  subspace_subscriber_close(&sub);
  subspace_publisher_close(&pub);
  subspace_client_close(&cli);
  printf("C1: ok\n");
  return 0;
}

/* C2: Verify kernel-owned /subspace/Statistics survives subscriber churn. */
int test_c2_subspace_ownership() {
  SubspaceClient cli{};
  if (!subspace_client_init(&cli, nullptr)) {
    return fail("C2", "subspace_client_init failed");
  }
  SubspaceSubscriber sub{};
  if (!subspace_create_subscriber(&cli, "/subspace/Statistics", false, &sub)) {
    subspace_client_close(&cli);
    return fail("C2", "subscribe /subspace/Statistics failed");
  }
  subspace_subscriber_close(&sub);
  if (!subspace_create_subscriber(&cli, "/subspace/Statistics", false, &sub)) {
    subspace_client_close(&cli);
    return fail("C2", "re-subscribe /subspace/Statistics failed");
  }
  subspace_subscriber_close(&sub);
  subspace_client_close(&cli);
  printf("C2: ok\n");
  return 0;
}

/* C3: Concurrent MADV_DONTNEED / munmap while another thread writes. */
volatile int g_c3_stop = 0;
volatile uintptr_t g_c3_addr = 0;

void* c3_writer(void*) {
  while (!g_c3_stop) {
    uintptr_t a = __atomic_load_n(&g_c3_addr, __ATOMIC_ACQUIRE);
    if (a != 0) {
      volatile uint64_t* p = reinterpret_cast<volatile uint64_t*>(a);
      *p = 0x1122334455667788ULL;
    }
  }
  return nullptr;
}

int test_c3_munmap_tlb_race() {
  void* mem = mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) {
    return fail("C3", "mmap failed");
  }
  __atomic_store_n(&g_c3_addr, reinterpret_cast<uintptr_t>(mem), __ATOMIC_RELEASE);
  pthread_t th{};
  if (pthread_create(&th, nullptr, c3_writer, nullptr) != 0) {
    munmap(mem, 4096);
    return fail("C3", "pthread_create failed");
  }
  for (int i = 0; i < 200; ++i) {
    (void)madvise(mem, 4096, MADV_DONTNEED);
  }
  g_c3_stop = 1;
  pthread_join(th, nullptr);
  __atomic_store_n(&g_c3_addr, 0, __ATOMIC_RELEASE);
  munmap(mem, 4096);
  printf("C3: ok\n");
  return 0;
}

/* C4: Close pidfd after child is reaped; read inherited signalfd after
 * creator exits and is reaped. With heap poisoning, a dangling Process*
 * faults immediately. */
int test_c4_pidfd_signalfd_uaf() {
  /* Part 1: pidfd */
  pid_t child = fork();
  if (child < 0) {
    return fail("C4", "fork(pidfd) failed");
  }
  if (child == 0) {
    _exit(0);
  }
  int pfd = static_cast<int>(syscall(SYS_pidfd_open, child, 0));
  if (pfd < 0) {
    waitpid(child, nullptr, 0);
    return fail("C4", "pidfd_open failed");
  }
  int st = 0;
  if (waitpid(child, &st, 0) != child) {
    close(pfd);
    return fail("C4", "waitpid(pidfd) failed");
  }
  close(pfd);

  /* Part 2: inherited signalfd after creator exits */
  int pipefd[2]{-1, -1};
  if (pipe(pipefd) != 0) {
    return fail("C4", "pipe failed");
  }
  pid_t mid = fork();
  if (mid < 0) {
    return fail("C4", "fork(signalfd) failed");
  }
  if (mid == 0) {
    close(pipefd[0]);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    int sfd = signalfd(-1, &mask, SFD_NONBLOCK);
    pid_t gc = fork();
    if (gc == 0) {
      /* Wait until parent (mid) exits and is reaped by grandparent. */
      usleep(50000);
      struct signalfd_siginfo info{};
      (void)read(sfd, &info, sizeof(info));
      close(sfd);
      char ok = '1';
      (void)write(pipefd[1], &ok, 1);
      close(pipefd[1]);
      _exit(0);
    }
    close(sfd);
    close(pipefd[1]);
    _exit(0);
  }
  close(pipefd[1]);
  waitpid(mid, &st, 0);
  char ch = 0;
  if (read(pipefd[0], &ch, 1) != 1 || ch != '1') {
    close(pipefd[0]);
    return fail("C4", "grandchild signalfd read failed");
  }
  close(pipefd[0]);
  printf("C4: ok\n");
  return 0;
}

/* C5: Connect Unix DGRAM socket A to B, close B, then send on A. */
int test_c5_unix_dgram_dangling_peer() {
  const char* path = "/tmp/safety_c5_dgram.sock";
  unlink(path);
  int b = socket(AF_UNIX, SOCK_DGRAM, 0);
  int a = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (a < 0 || b < 0) {
    return fail("C5", "socket failed");
  }
  struct sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
  if (bind(b, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(a);
    close(b);
    return fail("C5", "bind failed");
  }
  if (connect(a, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(a);
    close(b);
    unlink(path);
    return fail("C5", "connect failed");
  }
  close(b);
  unlink(path);
  ssize_t n = send(a, "hi", 2, 0);
  close(a);
  if (n >= 0) {
    return fail("C5", "send to closed dgram peer unexpectedly succeeded");
  }
  printf("C5: ok\n");
  return 0;
}

/* H1: Concurrent tmpfs write_at/read_at while a sibling grows/truncates the
 * file, plus eventfd parked-reader wakeup (kRetryWait). */
struct H1Arg {
  int fd;
  volatile int stop;
};

void* h1_grower(void* arg) {
  auto* a = static_cast<H1Arg*>(arg);
  char buf[2048];
  memset(buf, 'A', sizeof(buf));
  while (!a->stop) {
    (void)pwrite(a->fd, buf, sizeof(buf), 0);
    (void)ftruncate(a->fd, 64);
    (void)ftruncate(a->fd, 4096);
  }
  return nullptr;
}

void* h1_efd_writer(void* arg) {
  int efd = *static_cast<int*>(arg);
  usleep(20000);
  uint64_t v = 7;
  (void)write(efd, &v, sizeof(v));
  return nullptr;
}

int test_h1_sleeping_copies() {
  const char* path = "/dev/shm/safety_h1_tmpfs";
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    return fail("H1", "open tmpfs file failed");
  }
  H1Arg arg{fd, 0};
  pthread_t th{};
  if (pthread_create(&th, nullptr, h1_grower, &arg) != 0) {
    close(fd);
    unlink(path);
    return fail("H1", "pthread_create(h1_grower) failed");
  }
  char buf[1024];
  memset(buf, 'B', sizeof(buf));
  for (int i = 0; i < 200; ++i) {
    (void)pwrite(fd, buf, sizeof(buf), 0);
    (void)pread(fd, buf, sizeof(buf), 0);
  }
  arg.stop = 1;
  pthread_join(th, nullptr);
  close(fd);
  unlink(path);

  /* Parked eventfd reader wakeup via kRetryWait. */
  int efd = eventfd(0, 0);
  if (efd < 0) {
    return fail("H1", "eventfd failed");
  }
  pthread_t wth{};
  if (pthread_create(&wth, nullptr, h1_efd_writer, &efd) != 0) {
    close(efd);
    return fail("H1", "pthread_create(h1_efd_writer) failed");
  }
  uint64_t got = 0;
  ssize_t n = read(efd, &got, sizeof(got));
  pthread_join(wth, nullptr);
  close(efd);
  if (n != sizeof(got) || got != 7) {
    return fail("H1", "eventfd parked read mismatch");
  }
  printf("H1: ok\n");
  return 0;
}

/* H2: Cross-user kill/pidfd_getfd rejected; mprotect on RO MAP_SHARED rejected. */
int test_h2_authorization() {
  /* Part 1: mprotect(PROT_WRITE) on read-only MAP_SHARED file must fail. */
  const char* path = "/dev/shm/safety_h2_ro";
  int wfd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (wfd < 0) {
    return fail("H2", "open(wfd) failed");
  }
  char page[4096]{};
  if (write(wfd, page, sizeof(page)) != sizeof(page)) {
    close(wfd);
    unlink(path);
    return fail("H2", "write failed");
  }
  close(wfd);

  int rfd = open(path, O_RDONLY);
  if (rfd < 0) {
    unlink(path);
    return fail("H2", "open(rfd) failed");
  }
  void* m = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, rfd, 0);
  close(rfd);
  unlink(path);
  if (m == MAP_FAILED) {
    return fail("H2", "mmap(RO, MAP_SHARED) failed");
  }
  int mprc = mprotect(m, 4096, PROT_READ | PROT_WRITE);
  munmap(m, 4096);
  if (mprc == 0) {
    return fail("H2", "mprotect(RW) on read-only MAP_SHARED unexpectedly succeeded");
  }

  /* Part 2: unprivileged child (uid 1000) cannot kill or pidfd_getfd root parent. */
  pid_t parent = getpid();
  pid_t child = fork();
  if (child < 0) {
    return fail("H2", "fork failed");
  }
  if (child == 0) {
    if (setuid(1000) != 0) {
      _exit(2);
    }
    if (kill(parent, 0) == 0 || errno != EPERM) {
      _exit(3);
    }
    int pfd = static_cast<int>(syscall(SYS_pidfd_open, parent, 0));
    if (pfd >= 0) {
      int got = static_cast<int>(syscall(SYS_pidfd_getfd, pfd, 0, 0));
      int err = errno;
      close(pfd);
      if (got >= 0) {
        close(got);
        _exit(4);
      }
      if (err != EPERM && err != EACCES) {
        _exit(5);
      }
    }
    _exit(0);
  }
  int st = 0;
  if (waitpid(child, &st, 0) != child || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    return fail("H2", "cross-user kill/pidfd_getfd check failed");
  }
  printf("H2: ok\n");
  return 0;
}

/* H3: Unprivileged BLKRRPART must fail with EPERM. */
int test_h3_blkrrpart_perm() {
  constexpr unsigned long kBlkRrPart = 0x125ful;
  pid_t child = fork();
  if (child < 0) {
    return fail("H3", "fork failed");
  }
  if (child == 0) {
    if (setuid(1000) != 0) {
      _exit(2);
    }
    int fd = open("/dev/vda", O_RDONLY);
    if (fd < 0) {
      /* If /dev/vda is not readable by uid 1000, that also prevents BLKRRPART. */
      _exit(0);
    }
    int rc = ioctl(fd, kBlkRrPart, 0);
    int err = errno;
    close(fd);
    if (rc == 0) {
      _exit(3);
    }
    if (err != EPERM && err != EACCES && err != EBUSY) {
      _exit(4);
    }
    _exit(0);
  }
  int st = 0;
  if (waitpid(child, &st, 0) != child || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    return fail("H3", "BLKRRPART privilege check failed");
  }
  printf("H3: ok\n");
  return 0;
}

/* M4: usb_storage.ko cannot be unloaded while /dev/sda is open. */
int run_tool(const char* path, const char* arg) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    execl(path, path, arg, static_cast<char*>(nullptr));
    _exit(127);
  }
  int st = 0;
  if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
  return WEXITSTATUS(st);
}

int test_m4_module_unload_busy() {
  if (run_tool("/sbin/insmod", "/lib/modules/usb_storage.ko") != 0) {
    /* usb_storage.ko needs the built-in xHCI core, so it cannot load in
     * kernel_services builds (xhcid owns the controller). Skip there; the
     * monolithic config exercises the unload-busy path for real. */
    printf("M4: skipped (usb_storage.ko unavailable in this config)\n");
    return 0;
  }
  int fd = open("/dev/sda", O_RDONLY);
  if (fd < 0) {
    (void)run_tool("/sbin/rmmod", "usb_storage");
    return fail("M4", "open /dev/sda failed");
  }
  int busy_rc = run_tool("/sbin/rmmod", "usb_storage");
  close(fd);
  int ok_rc = run_tool("/sbin/rmmod", "usb_storage");
  if (busy_rc == 0) {
    return fail("M4", "rmmod succeeded while /dev/sda open");
  }
  if (ok_rc != 0) {
    return fail("M4", "rmmod failed after /dev/sda closed");
  }
  printf("M4: ok\n");
  return 0;
}

/* M2: W^X refuses user RWX mappings in mmap() and mprotect(). */
int test_m2_user_wx() {
  void* rwx = mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (rwx != MAP_FAILED) {
    munmap(rwx, 4096);
    return fail("M2", "mmap(PROT_READ|PROT_WRITE|PROT_EXEC) unexpectedly succeeded");
  }
  void* rw = mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (rw == MAP_FAILED) {
    return fail("M2", "mmap(RW) failed");
  }
  int rc = mprotect(rw, 4096, PROT_READ | PROT_WRITE | PROT_EXEC);
  munmap(rw, 4096);
  if (rc == 0) {
    return fail("M2", "mprotect(RWX) unexpectedly succeeded");
  }
  printf("M2: ok\n");
  return 0;
}

}  // namespace

int main() {
  if (test_c1_subspace_slot_id() != 0) return 1;
  if (test_c2_subspace_ownership() != 0) return 1;
  if (test_c3_munmap_tlb_race() != 0) return 1;
  if (test_c4_pidfd_signalfd_uaf() != 0) return 1;
  if (test_c5_unix_dgram_dangling_peer() != 0) return 1;
  if (test_h1_sleeping_copies() != 0) return 1;
  if (test_h2_authorization() != 0) return 1;
  if (test_h3_blkrrpart_perm() != 0) return 1;
  if (test_m4_module_unload_busy() != 0) return 1;
  if (test_m2_user_wx() != 0) return 1;
  printf("SAFETY-TEST-PASS\n");
  return 0;
}
