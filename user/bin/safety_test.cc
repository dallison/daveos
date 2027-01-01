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

}  // namespace

int main() {
  if (test_c1_subspace_slot_id() != 0) return 1;
  if (test_c2_subspace_ownership() != 0) return 1;
  if (test_c3_munmap_tlb_race() != 0) return 1;
  if (test_c4_pidfd_signalfd_uaf() != 0) return 1;
  if (test_c5_unix_dgram_dangling_peer() != 0) return 1;
  printf("SAFETY-TEST-PASS\n");
  return 0;
}
