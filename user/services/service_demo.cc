/*
 * Tests for userspace driver services. Run as root.
 *
 *   service_demo device          /dev/gpiochip0 behaviour, for any backend
 *   service_demo bench <label>   ioctl latency and resource use
 *   service_demo stale           old files stay dead across a gpiod crash
 *   service_demo faults          endpoint protocol; acts as its own driver
 *   service_demo payload         /dev/svcbench data, for svcbenchd echo
 *   service_demo bulk <label>    /dev/svcbench throughput, for any backend
 *   service_demo net netd        userspace UDP and TCP
 *   service_demo net stopped     neither transport without netd
 *   service_demo net             kernel UDP and TCP (non-service builds)
 *   service_demo pinmux <mode>   kernel pinmux claims (i2c/spi modules)
 *   service_demo pinmuxgpiod <m> gpiod honouring those claims
 *   service_demo execat <path> [name]  exec a file or a relative directory entry
 *   service_demo ext4 <path>    multi-request writes, truncate and sync
 *   service_demo ext4-full <path>  fail one request with three blocks free
 *   service_demo ext4-ops <dir>    exercise writable namespace and metadata
 *   service_demo ext4-check <dir>  verify persisted results after remount
 *   service_demo ext4-stale <fd>   check a detached storage generation
 *   service_demo loop-image <file> <alias>   check ext4 loop grant exclusion
 */
#include "gpio_abi.h"
#include "service.h"
#include "subspace/shm_layout.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <davecc_daveos_syscalls.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

namespace {

namespace service = daveos::service;
using service::Endpoint;
using service::Reply;
using service::Request;

constexpr char kNode[] = "/dev/gpiochip0";
constexpr int kMaxInFlight = 32;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      printf("service_demo: line %d: %s (errno %d)\n", __LINE__, #cond,   \
             errno);                                                      \
      fflush(stdout);                                                     \
      _exit(1);                                                           \
    }                                                                     \
  } while (0)

/* 0 or -errno. */
int gpio(int fd, uint32_t req, void* arg) {
  return static_cast<int>(syscall(SYS_ioctl, fd, static_cast<long>(req),
                                  reinterpret_cast<long>(arg)));
}

int open_node() { return open(kNode, O_RDWR | O_CLOEXEC); }

int get_info(int fd) {
  DaveosGpioChipInfo info{};
  return gpio(fd, DAVEOS_GPIO_GET_CHIPINFO, &info);
}

int configure(int fd, uint32_t line, uint32_t flags) {
  DaveosGpioConfig cfg{line, flags};
  return gpio(fd, DAVEOS_GPIO_SET_CONFIG, &cfg);
}

int set_values(int fd, uint64_t mask, uint64_t bits) {
  DaveosGpioValues v{mask, bits};
  return gpio(fd, DAVEOS_GPIO_SET_VALUES, &v);
}

uint64_t get_values(int fd, uint64_t mask) {
  DaveosGpioValues v{mask, ~0ull};
  CHECK(gpio(fd, DAVEOS_GPIO_GET_VALUES, &v) == 0);
  return v.bits;
}

void reap(pid_t pid, int want) {
  int status = 0;
  pid_t got;
  while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
  }
  CHECK(got == pid);
  if (status != want) {
    printf("service_demo: child status 0x%x, expected 0x%x\n", status, want);
  }
  CHECK(status == want);
}

int device() {
  int fd = open_node();
  CHECK(fd >= 0);
  DaveosGpioChipInfo info{};
  CHECK(gpio(fd, DAVEOS_GPIO_GET_CHIPINFO, &info) == 0);
  CHECK(strcmp(info.name, "gpiochip0") == 0 && strcmp(info.label, "soft") == 0);
  CHECK(info.lines == 54 && info.flags == 0);

  CHECK(configure(fd, 0, DAVEOS_GPIO_LINE_OUTPUT) == 0);
  CHECK(configure(fd, 1, DAVEOS_GPIO_LINE_OUTPUT |
                             DAVEOS_GPIO_LINE_INIT_HIGH) == 0);
  CHECK(configure(fd, 53, DAVEOS_GPIO_LINE_INPUT |
                              DAVEOS_GPIO_LINE_PULL_UP) == 0);
  CHECK(configure(fd, 52, DAVEOS_GPIO_LINE_INPUT |
                              DAVEOS_GPIO_LINE_PULL_DOWN) == 0);
  CHECK(get_values(fd, ~0ull) == ((1ull << 53) | 2));
  CHECK(set_values(fd, 3, 1) == 0);
  CHECK(get_values(fd, 3) == 1);

  /* Errors. The ioctl syscall reports EINVAL from a driver as ENOTTY. */
  CHECK(configure(fd, 54, DAVEOS_GPIO_LINE_OUTPUT) == -ENOTTY);
  CHECK(configure(fd, 0, 0) == -ENOTTY);
  CHECK(configure(fd, 0, DAVEOS_GPIO_LINE_OUTPUT | DAVEOS_GPIO_LINE_INPUT) ==
        -ENOTTY);
  CHECK(set_values(fd, 0, 0) == -ENOTTY);
  CHECK(set_values(fd, 1ull << 53, 0) == -ENOTTY);
  CHECK(gpio(fd, 0x47ff, &info) == -ENOTSUP);
  CHECK(gpio(fd, DAVEOS_GPIO_GET_CHIPINFO, nullptr) == -EFAULT);
  CHECK(gpio(fd, DAVEOS_GPIO_SET_CONFIG, nullptr) == -EFAULT);
  void* ro = mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(ro != MAP_FAILED);
  CHECK(gpio(fd, DAVEOS_GPIO_GET_CHIPINFO, ro) == -EFAULT);
  munmap(ro, 4096);
  char byte = 0;
  CHECK(read(fd, &byte, 1) == -1 && errno == EFAULT);
  CHECK(write(fd, &byte, 1) == -1 && errno == EFAULT);

  /* The file survives until its last descriptor closes. */
  int copy = dup(fd);
  CHECK(copy >= 0 && close(fd) == 0);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    CHECK(set_values(copy, 3, 2) == 0);
    _exit(0);
  }
  reap(pid, 0);
  CHECK(get_values(copy, 3) == 2);

  /* A result written to a page shared after fork stays in the caller. */
  static DaveosGpioValues shared;
  shared = {3, 0};
  pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    CHECK(gpio(copy, DAVEOS_GPIO_GET_VALUES, &shared) == 0);
    CHECK(shared.bits == 2);
    _exit(0);
  }
  reap(pid, 0);
  CHECK(shared.bits == 0);
  close(copy);
  printf("service_demo: device PASS\n");
  return 0;
}

uint64_t now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
}

/* The number after |key| in a /proc text file, or -1. */
long long proc_value(const char* path, const char* key) {
  FILE* f = fopen(path, "r");
  if (f == nullptr) {
    return -1;
  }
  char line[512];
  long long value = -1;
  const size_t n = strlen(key);
  while (fgets(line, sizeof(line), f) != nullptr) {
    if (strncmp(line, key, n) == 0) {
      value = atoll(line + n);
      break;
    }
  }
  fclose(f);
  return value;
}

long long cpu_busy_ticks() {
  FILE* f = fopen("/proc/stat", "r");
  long long user = 0;
  long long nice = 0;
  long long system = 0;
  if (f == nullptr ||
      fscanf(f, "cpu %lld %lld %lld", &user, &nice, &system) != 3) {
    user = nice = system = 0;
  }
  if (f != nullptr) {
    fclose(f);
  }
  return user + nice + system;
}

int bench(const char* label) {
  constexpr int kWarm = 1000;
  constexpr int kSamples = 20000;
  static uint32_t ns[kSamples];
  int fd = open_node();
  CHECK(fd >= 0);
  CHECK(configure(fd, 0, DAVEOS_GPIO_LINE_OUTPUT) == 0);
  for (int i = 0; i < kWarm; i++) {
    (void)get_values(fd, 1);
  }
  /* Throughput and cost, without the clock calls. */
  const long long ctxt = proc_value("/proc/stat", "ctxt ");
  const long long busy = cpu_busy_ticks();
  const uint64_t begin = now_ns();
  for (int i = 0; i < kSamples; i++) {
    (void)get_values(fd, 1);
  }
  const uint64_t total = now_ns() - begin;
  const long long switches = proc_value("/proc/stat", "ctxt ") - ctxt;
  const long long ticks = cpu_busy_ticks() - busy;

  /* Latency. The cheapest clock pair is taken off every sample. */
  uint64_t overhead = ~0ull;
  for (int i = 0; i < kWarm; i++) {
    const uint64_t t0 = now_ns();
    overhead = std::min(overhead, now_ns() - t0);
  }
  for (int i = 0; i < kSamples; i++) {
    const uint64_t t0 = now_ns();
    (void)get_values(fd, 1);
    ns[i] = static_cast<uint32_t>(now_ns() - t0 - overhead);
  }
  std::sort(ns, ns + kSamples);
  printf("bench %s: p50=%uns p99=%uns max=%uns ops/s=%llu "
         "ctxt/op=%lld.%02lld cpu_ticks=%lld wall_ms=%llu clock=%lluns\n",
         label, ns[kSamples / 2], ns[kSamples / 100 * 99], ns[kSamples - 1],
         static_cast<unsigned long long>(kSamples * 1000000000ull / total),
         switches / kSamples, switches % kSamples * 100 / kSamples, ticks,
         static_cast<unsigned long long>(total / 1000000),
         static_cast<unsigned long long>(overhead));
  close(fd);
  return 0;
}

/* The pid of the running gpiod, or -1. */
pid_t find_gpiod() {
  DIR* dir = opendir("/proc");
  CHECK(dir != nullptr);
  pid_t found = -1;
  while (dirent* e = readdir(dir)) {
    const int pid = atoi(e->d_name);
    if (pid <= 0) {
      continue;
    }
    char path[64];
    char name[256] = {};
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      continue;
    }
    (void)read(fd, name, sizeof(name) - 1);
    close(fd);
    if (strcmp(name, "/sbin/gpiod") == 0) {
      found = pid;
      break;
    }
  }
  closedir(dir);
  return found;
}

int stale() {
  int old = open_node();
  CHECK(old >= 0);
  CHECK(configure(old, 5, DAVEOS_GPIO_LINE_OUTPUT |
                              DAVEOS_GPIO_LINE_INIT_HIGH) == 0);
  for (int round = 0; round < 3; round++) {
    const pid_t pid = find_gpiod();
    CHECK(pid > 0);
    CHECK(kill(pid, SIGKILL) == 0);
    int fresh = -1;
    int rc = 0;
    for (int i = 0; i < 300; i++) {
      usleep(10000);
      rc = get_info(old);
      CHECK(rc == -EIO || (rc == 0 && fresh < 0));
      fresh = open_node();
      if (fresh >= 0 && rc == -EIO) {
        break;
      }
      CHECK(fresh >= 0 || errno == ENXIO);
      if (fresh >= 0) {
        close(fresh);
        fresh = -1;
      }
    }
    CHECK(fresh >= 0 && rc == -EIO);
    /* New state, and the old file did not move to it. */
    CHECK(get_values(fresh, 1u << 5) == 0);
    CHECK(get_info(old) == -EIO);
    close(old);
    old = fresh;
    CHECK(configure(old, 5, DAVEOS_GPIO_LINE_OUTPUT |
                                DAVEOS_GPIO_LINE_INIT_HIGH) == 0);
  }
  close(old);
  printf("service_demo: stale PASS\n");
  return 0;
}

/* The live binding of a fault test. */
int g_binding = -1;

/* Fork a child that makes one GET_CHIPINFO call and expects |want|. It must
 * not hold the endpoint or binding, or closing ours would not be the final
 * close. */
pid_t caller(int fd, int endpoint, int want) {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    close(endpoint);
    close(g_binding);
    const int rc = get_info(fd);
    if (rc != want) {
      printf("service_demo: caller got %d, expected %d\n", rc, want);
      fflush(stdout);
    }
    _exit(rc == want ? 0 : 1);
  }
  return pid;
}

/* Wait for a request with this body. */
const Request& take(Endpoint& ep, int body) {
  const Request* req = ep.next();
  CHECK(req != nullptr);
  CHECK(req->version() == DAVEOS_SERVICE_VERSION);
  if (req->body_case() != body) {
    printf("service_demo: got request body %d, expected %d\n",
           req->body_case(), body);
  }
  CHECK(req->body_case() == body);
  return *req;
}

constexpr int kChipInfo = Request::kGpioGetChipInfoFieldNumber;
constexpr int kCancel = Request::kCancelFieldNumber;
constexpr int kRelease = Request::kReleaseFieldNumber;

void fill_info(Reply& msg) {
  auto* info = msg.mutable_gpio_chip_info();
  info->set_name("gpiochip0");
  info->set_label("fake");
  info->set_lines(1);
  info->set_flags(0);
}

/* What a request needs to be answered after its slot has gone. */
struct Ticket {
  uint64_t generation;
  uint64_t request_id;
};

Ticket ticket(const Request& req) {
  return {req.generation(), req.request_id()};
}

/* Answer a request the kernel no longer has. */
void reply_stale(Endpoint& ep, Ticket t) {
  const uint64_t before = ep.stats().stale;
  CHECK(ep.send(t.generation, t.request_id, 0, fill_info));
  CHECK(ep.stats().stale == before + 1);
}

void on_alarm(int) {}

/* What the fault tests are running on. */
uint32_t g_transport = DAVEOS_SERVICE_TRANSPORT_SUBSPACE;
bool on_pipe() { return g_transport == DAVEOS_SERVICE_TRANSPORT_PIPE; }

void test_admission() {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    CHECK(setgid(65534) == 0 && setuid(65534) == 0);
    CHECK(service::bind(DAVEOS_SERVICE_CLASS_GPIO) == -1 && errno == EPERM);
    _exit(0);
  }
  reap(pid, 0);
  CHECK(service::bind(999) == -1 && errno == EINVAL);

  CHECK(service::bind(DAVEOS_SERVICE_CLASS_GPIO, 3) == -1 && errno == EINVAL);

  int binding = service::bind(DAVEOS_SERVICE_CLASS_GPIO, g_transport);
  CHECK(binding >= 0);
  g_binding = binding;
  CHECK(service::bind(DAVEOS_SERVICE_CLASS_GPIO) == -1 && errno == EBUSY);
  CHECK((fcntl(binding, F_GETFD) & FD_CLOEXEC) != 0);
  CHECK(open_node() == -1 && errno == ENXIO);

  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0 && (fcntl(ep, F_GETFD) & FD_CLOEXEC) != 0);
  CHECK(service::make_endpoint(binding) == -1 && errno == EBUSY);
  /* An endpoint carries no authority to create another. */
  CHECK(service::make_endpoint(ep) == -1);
  char small[16];
  CHECK(read(ep, small, sizeof(small)) == -1);
  pollfd p{ep, POLLIN, 0};
  CHECK(poll(&p, 1, 0) == 0);

  /* Closing the binding revokes the endpoint and removes the device. */
  int fd = open_node();
  CHECK(fd >= 0);
  pid = caller(fd, ep, -EIO);
  {
    Endpoint driver(ep);
    CHECK(driver.ok());
    Endpoint second(ep); /* the channels are handed out once */
    CHECK(!second.ok() && errno == EBUSY);
    take(driver, kChipInfo);
    close(binding);
    reap(pid, 0);
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP) != 0);
    CHECK(driver.next() == nullptr);
    CHECK(driver.is_pipe() == on_pipe());
    CHECK(!driver.send(1, 1, 0, fill_info));
  }
  /* No driver is registered now, as after rmmod. ENXIO means a supervisor
   * holds the device but its driver is not running. */
  CHECK(open_node() == -1 && errno == ENOENT);
  close(fd);
  close(ep);
}

void test_replies(int binding) {
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  Endpoint driver(ep);
  CHECK(driver.ok());
  int fd = open_node();
  CHECK(fd >= 0);

  pid_t pid = caller(fd, ep, 0);
  const Request* req = &take(driver, kChipInfo);
  CHECK(req->caller().pid() == static_cast<uint32_t>(pid));
  CHECK(req->caller().uid() == 0);
  const Ticket t = ticket(*req);
  reply_stale(driver, {t.generation - 1, t.request_id});
  reply_stale(driver, {t.generation, t.request_id + 1});
  CHECK(driver.reply(*req, 0, fill_info));
  CHECK(driver.stats().completed == 1);
  reply_stale(driver, t);
  reap(pid, 0);

  /* A reply without the right body fails the call. */
  pid = caller(fd, ep, -EIO);
  req = &take(driver, kChipInfo);
  CHECK(driver.reply(*req, 0));
  reap(pid, 0);
  pid = caller(fd, ep, -EIO);
  req = &take(driver, kChipInfo);
  CHECK(driver.reply(*req, 0, [](Reply& msg) {
    msg.mutable_gpio_values()->set_mask(1);
  }));
  reap(pid, 0);
  pid = caller(fd, ep, -EIO);
  req = &take(driver, kChipInfo);
  CHECK(driver.reply(*req, -EIO, fill_info));
  reap(pid, 0);
  CHECK(driver.stats().malformed == 3);

  // The fixed header fits, but the nested string does not. The endpoint
  // must return the error to the original caller, then accept more calls.
  pid = caller(fd, ep, -ENOMEM);
  req = &take(driver, kChipInfo);
  CHECK(driver.reply(*req, 0, [](Reply& msg) {
    static const char large[DAVEOS_SERVICE_PAYLOAD_OFFSET]{};
    msg.mutable_gpio_chip_info()->set_label(std::string_view(large, sizeof(large)));
  }));
  reap(pid, 0);

  /* Statuses a driver may not invent. */
  const struct {
    int status;
    int want;
  } statuses[] = {{-EINVAL, -ENOTTY}, {-ENOTSUP, -ENOTSUP}, {-EINTR, -EIO},
                  {-ETIMEDOUT, -EIO}, {5, -EIO},            {-4000, -EIO}};
  for (const auto& s : statuses) {
    pid = caller(fd, ep, s.want);
    req = &take(driver, kChipInfo);
    CHECK(driver.reply(*req, s.status));
    reap(pid, 0);
  }

  /* RELEASE follows the last close, once. */
  const uint64_t object = req->object_id();
  int copy = dup(fd);
  close(fd);
  CHECK(driver.try_next() == nullptr);
  close(copy);
  CHECK(take(driver, kRelease).object_id() == object);
  CHECK(driver.try_next() == nullptr);
  CHECK(driver.stats().corrupt == 0);
  close(ep);
}

/* A driver that stops reading can not make the kernel queue without limit. */
void test_open_limit(int binding) {
  constexpr int kMaxObjects = 1024;
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  Endpoint driver(ep);
  CHECK(driver.ok());
  int opens = 0;
  int fd;
  while ((fd = open_node()) >= 0) {
    close(fd);
    opens++;
    CHECK(opens < 2 * kMaxObjects);
  }
  CHECK(errno == EAGAIN);
  /* Those already in the channel no longer count. */
  CHECK(opens >= kMaxObjects);
  /* Only 64 fit in the channel, so this also needs the wake-up rule. */
  for (int i = 0; i < opens; i++) {
    take(driver, kRelease);
  }
  fd = open_node();
  CHECK(fd >= 0);
  close(fd);
  close(ep);
}

void test_interrupts(int binding) {
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  Endpoint driver(ep);
  CHECK(driver.ok());
  int fd = open_node();
  CHECK(fd >= 0);

  /* SA_RESTART must not replay an operation the driver may have done. */
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    close(ep);
    struct sigaction sa{};
    sa.sa_handler = on_alarm;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, nullptr);
    _exit(get_info(fd) == -EINTR ? 0 : 1);
  }
  const Ticket first = ticket(take(driver, kChipInfo));
  CHECK(kill(pid, SIGUSR1) == 0);
  reap(pid, 0);
  CHECK(take(driver, kCancel).cancel().request_id() == first.request_id);
  reply_stale(driver, first);

  /* Killed outright. */
  pid = caller(fd, ep, 0);
  const Ticket second = ticket(take(driver, kChipInfo));
  CHECK(kill(pid, SIGKILL) == 0);
  reap(pid, SIGKILL);
  reply_stale(driver, second);
  take(driver, kCancel);

  /* Full request table: refused at once, and usable again afterwards. */
  pid_t pids[kMaxInFlight];
  for (pid_t& p : pids) {
    p = caller(fd, ep, -EIO);
  }
  for (int i = 0; i < kMaxInFlight; i++) {
    take(driver, kChipInfo);
  }
  CHECK(get_info(fd) == -EAGAIN);
  CHECK(kill(pids[0], SIGKILL) == 0);
  reap(pids[0], SIGKILL);
  take(driver, kCancel);
  pids[0] = caller(fd, ep, -EIO);
  take(driver, kChipInfo);

  /* The driver dies with all of them waiting. */
  close(ep);
  for (pid_t p : pids) {
    reap(p, 0);
  }
  CHECK(get_info(fd) == -EIO);
  CHECK(open_node() == -1 && errno == ENXIO);
  int next = service::make_endpoint(binding);
  CHECK(next >= 0);
  CHECK(get_info(fd) == -EIO);
  int fresh = open_node();
  CHECK(fresh >= 0);
  Endpoint restarted(next);
  CHECK(restarted.ok());
  pid = caller(fresh, next, 0);
  const Request& req = take(restarted, kChipInfo);
  CHECK(req.generation() != first.generation);
  /* An answer meant for the previous generation. */
  reply_stale(restarted, first);
  CHECK(restarted.reply(req, 0, fill_info));
  reap(pid, 0);
  close(fresh);
  close(fd);
  close(next);
}

void test_timeout(int binding) {
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  Endpoint driver(ep);
  CHECK(driver.ok());
  int fd = open_node();
  CHECK(fd >= 0);
  printf("service_demo: waiting for the 5 s request timeout\n");
  fflush(stdout);
  const uint64_t begin = now_ns();
  CHECK(get_info(fd) == -ETIMEDOUT);
  const uint64_t ms = (now_ns() - begin) / 1000000;
  CHECK(ms >= 4900 && ms < 6000);
  const Ticket t = ticket(take(driver, kChipInfo));
  take(driver, kCancel);
  reply_stale(driver, t);
  close(fd);
  close(ep);
}

uint64_t g_random = 0x9e3779b97f4a7c15ull;
uint64_t random64() {
  g_random ^= g_random << 13;
  g_random ^= g_random >> 7;
  g_random ^= g_random << 17;
  return g_random;
}

/* Damaged Phaser replies. The kernel must reject or survive every one. */
void test_reply_fuzz(int binding) {
  constexpr int kRounds = 20000;
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  Endpoint driver(ep);
  CHECK(driver.ok());
  int fd = open_node();
  CHECK(fd >= 0);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    close(ep);
    close(g_binding);
    struct {
      DaveosGpioChipInfo info;
      uint8_t guard[64];
    } out;
    for (int i = 0; i < kRounds; i++) {
      memset(&out, 0x5a, sizeof(out));
      const int rc = gpio(fd, DAVEOS_GPIO_GET_CHIPINFO, &out.info);
      CHECK(rc <= 0 && rc > -134);
      for (uint8_t b : out.guard) {
        CHECK(b == 0x5a);
      }
      CHECK(rc != 0 ||
            (memchr(out.info.name, 0, sizeof(out.info.name)) != nullptr &&
             memchr(out.info.label, 0, sizeof(out.info.label)) != nullptr));
    }
    _exit(0);
  }
  alignas(8) static uint8_t bytes[DAVEOS_SERVICE_PAYLOAD_OFFSET];
  for (int i = 0; i < kRounds; i++) {
    const Ticket t = ticket(take(driver, kChipInfo));
    size_t len;
    {
      auto created = Reply::TryCreateMutable(bytes, sizeof(bytes));
      CHECK(created.ok());
      Reply msg = std::move(*created);
      msg.set_version(DAVEOS_SERVICE_VERSION);
      msg.set_generation(t.generation);
      msg.set_request_id(t.request_id);
      msg.set_status(0);
      fill_info(msg);
      msg.Finalize();
      len = msg.Size();
    }
    for (uint64_t n = random64() % 4 + 1; n > 0; n--) {
      const uint64_t r = random64();
      if ((r & 7) == 0) {
        len = (r >> 8) % sizeof(bytes) + 1;
      } else if ((r & 7) < 4) {
        bytes[(r >> 8) % len] = static_cast<uint8_t>(r >> 32);
      } else {
        /* Offsets and lengths are 32-bit words. */
        const uint32_t word = static_cast<uint32_t>(
            (r & 8) != 0 ? r >> 32 : (r >> 32) % (2 * sizeof(bytes)));
        memcpy(bytes + (r >> 8) % (sizeof(bytes) / 4) * 4, &word,
               sizeof(word));
      }
    }
    CHECK(driver.send_raw(bytes, len));
    /* The damaged reply may not have named the request, or may have. */
    CHECK(driver.send(t.generation, t.request_id, 0, fill_info));
  }
  reap(pid, 0);
  const DaveosServiceStats s = driver.stats();
  printf("service_demo: fuzzed replies: completed %llu stale %llu "
         "malformed %llu corrupt %llu\n",
         static_cast<unsigned long long>(s.completed),
         static_cast<unsigned long long>(s.stale),
         static_cast<unsigned long long>(s.malformed),
         static_cast<unsigned long long>(s.corrupt));
  CHECK(s.malformed > 0 && s.completed > 0 && s.corrupt == 0);
  CHECK(s.completed + s.stale + s.malformed == 2ull * kRounds);
  close(fd);
  close(ep);
}

/* A slot that claims more bytes than it has, or a buffer that isn't there. */
void test_bad_slots(int binding) {
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  Endpoint driver(ep);
  CHECK(driver.ok());
  SubspacePublisher& pub = driver.raw_replies();
  auto* ccb = static_cast<subspace::ChannelControlBlock*>(pub.ccb);
  for (int fd : {pub.ccb_fd, pub.buffer_fd, driver.raw_requests().ccb_fd,
                 driver.raw_requests().buffer_fd}) {
    CHECK(ftruncate(fd, 0) != 0);
    CHECK(ftruncate(fd, 1 << 24) != 0);
  }
  for (int i = 0; i < 200; i++) {
    SubspacePublisherSlot slot{};
    CHECK(subspace_get_message_buffer(&pub, 0, &slot));
    CHECK(subspace_publish_message(&pub, 64) != 0);
    subspace::MessageSlot& s = ccb->slots[slot.slot_id];
    if (i % 2 == 0) {
      s.message_size.store(i % 4 == 0 ? DAVEOS_SERVICE_PAYLOAD_OFFSET + 1 : ~0ull);
    } else {
      s.buffer_index.store(i);
    }
    s.id = -1000000;
    CHECK(driver.ring());
    s.id = slot.slot_id; /* our own client uses it */
    CHECK(driver.stats().corrupt == static_cast<uint64_t>(i) + 1);
  }
  close(ep);
}

/* Random damage to both control blocks while calls are being made. */
void test_channel_fuzz(int binding) {
  constexpr int kRounds = 100;
  constexpr int kCallers = 4;
  for (int round = 0; round < kRounds; round++) {
    int ep = service::make_endpoint(binding);
    CHECK(ep >= 0);
    Endpoint driver(ep);
    CHECK(driver.ok());
    int fd = open_node();
    CHECK(fd >= 0);
    pid_t pids[kCallers];
    for (pid_t& pid : pids) {
      pid = fork();
      CHECK(pid >= 0);
      if (pid == 0) {
        close(ep);
        close(g_binding);
        /* EIO is also what a damaged reply gives, so stop on a run of it. */
        for (int run = 0; run < 100;) {
          run = get_info(fd) == -EIO ? run + 1 : 0;
        }
        _exit(0);
      }
    }
    SubspaceSubscriber& in = driver.raw_requests();
    SubspacePublisher& out = driver.raw_replies();
    const struct {
      void* base;
      size_t size;
    } maps[] = {{in.ccb, in.ccb_size},
                {out.ccb, out.ccb_size},
                {in.buffer, in.buffer_size},
                {out.buffer, out.buffer_size}};
    for (int i = 0; i < 20000; i++) {
      const uint64_t r = random64();
      const auto& m = maps[r & 3];
      /* Mostly the header and slots, which come first. */
      const size_t span = (r & 4) != 0 ? m.size : m.size / 4;
      auto* word = static_cast<uint64_t*>(m.base) + (r >> 8) % (span / 8);
      const uint64_t v = random64();
      __atomic_store_n(word, (r & 8) != 0 ? v : v & 0xff, __ATOMIC_RELAXED);
      if (i % 32 == 0) {
        CHECK(driver.ring());
      }
    }
    close(ep);
    for (pid_t pid : pids) {
      reap(pid, 0);
    }
    close(fd);
    /* The destructor uses the control block; leave it nothing to find. */
    in.held_slot_id = -1;
    out.pending_slot_id = -1;
  }
}

void restart_rounds(int binding, int rounds) {
  for (int i = 0; i < rounds; i++) {
    int ep = service::make_endpoint(binding);
    CHECK(ep >= 0);
    int fd = open_node();
    CHECK(fd >= 0);
    pid_t pid = caller(fd, ep, -EIO);
    Endpoint driver(ep);
    CHECK(driver.ok());
    take(driver, kChipInfo);
    close(ep);
    reap(pid, 0);
    close(fd);
  }
}

void test_restarts(int binding) {
  /* munmap() keeps page-table pages until the process exits, so the rounds
   * run in a child and memory is compared once it has gone. */
  constexpr int kRounds = 1100;
  restart_rounds(binding, 100);
  const long long before = proc_value("/proc/meminfo", "MemFree:");
  const uint64_t begin = now_ns();
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    restart_rounds(binding, kRounds);
    _exit(0);
  }
  reap(pid, 0);
  const uint64_t us = (now_ns() - begin) / 1000 / kRounds;
  const long long after = proc_value("/proc/meminfo", "MemFree:");
  printf("service_demo: %d restarts, %lluus each, MemFree %lld -> %lld kB\n",
         kRounds, static_cast<unsigned long long>(us), before, after);
  CHECK(before > 0 && before - after < 64);
}

/* The endpoint goes away while another thread waits on it. */
void test_close_while_waiting() {
  for (int i = 0; i < 50; i++) {
    int binding = service::bind(DAVEOS_SERVICE_CLASS_BENCH,
                                DAVEOS_SERVICE_TRANSPORT_PIPE);
    CHECK(binding >= 0);
    int ep = service::make_endpoint(binding);
    CHECK(ep >= 0);
    pthread_t waiter;
    CHECK(pthread_create(&waiter, nullptr,
                         [](void* arg) -> void* {
                           static uint8_t buf[DAVEOS_SERVICE_PAYLOAD_OFFSET +
                                              DAVEOS_SVCBENCH_MAX];
                           const int fd = *static_cast<int*>(arg);
                           CHECK(read(fd, buf, sizeof(buf)) <= 0);
                           return nullptr;
                         },
                         &ep) == 0);
    usleep(2000);
    close(ep);
    close(binding);
    CHECK(pthread_join(waiter, nullptr) == 0);
  }
}

/* Replies that lie about how much data they carry. */
void test_payload_replies() {
  int binding = service::bind(DAVEOS_SERVICE_CLASS_BENCH, g_transport);
  CHECK(binding >= 0);
  g_binding = binding;
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  Endpoint driver(ep);
  CHECK(driver.ok() && driver.payload_max() == DAVEOS_SVCBENCH_MAX);
  int fd = open(DAVEOS_SVCBENCH_PATH, O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  const struct {
    bool write;
    uint32_t claim; /* payload_size, or the count written */
    uint32_t sent;  /* payload bytes really in the message */
    int want;       /* for a 100-byte call */
  } cases[] = {{false, 100, 100, 100}, {false, 7, 100, 7},
               {false, 0, 0, 0},       {false, 101, 200, -EIO},
               {false, 100, 99, -EIO}, {false, ~0u, 100, -EIO},
               {true, 100, 0, 100},    {true, 1, 0, 1},
               {true, 101, 0, -EIO},   {true, ~0u, 0, -EIO}};
  static uint8_t bytes[DAVEOS_SERVICE_PAYLOAD_OFFSET + 200];
  for (const auto& c : cases) {
    const uint64_t bad = driver.stats().malformed;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
      close(ep);
      close(g_binding);
      uint8_t buf[200];
      memset(buf, 0x5a, sizeof(buf));
      const ssize_t n = c.write ? write(fd, buf, 100) : read(fd, buf, 100);
      const int got = n < 0 ? -errno : static_cast<int>(n);
      if (got != c.want) {
        printf("service_demo: payload claim %u sent %u got %d\n", c.claim,
               c.sent, got);
      }
      CHECK(got == c.want);
      for (size_t i = 0; i < sizeof(buf); i++) {
        CHECK(buf[i] == (!c.write && got > static_cast<int>(i) ? 0xa5 : 0x5a));
      }
      _exit(0);
    }
    const Request& req = take(driver, c.write ? Request::kWriteFieldNumber
                                              : Request::kReadFieldNumber);
    CHECK(req.payload_size() == (c.write ? 100u : 0u));
    if (c.write) {
      CHECK(driver.payload()[0] == 0x5a && driver.payload()[99] == 0x5a);
      CHECK(driver.reply_written(req, c.claim));
    } else {
      memset(bytes, 0xa5, sizeof(bytes));
      auto created = Reply::TryCreateMutable(bytes,
                                             DAVEOS_SERVICE_PAYLOAD_OFFSET);
      CHECK(created.ok());
      Reply msg = std::move(*created);
      msg.set_version(DAVEOS_SERVICE_VERSION);
      msg.set_generation(req.generation());
      msg.set_request_id(req.request_id());
      msg.set_status(0);
      msg.set_payload_size(c.claim);
      msg.Finalize();
      CHECK(driver.send_raw(bytes, DAVEOS_SERVICE_PAYLOAD_OFFSET + c.sent));
    }
    reap(pid, 0);
    CHECK(driver.stats().malformed == bad + (c.want == -EIO));
  }
  close(fd);
  close(ep);
  close(binding);
}

int open_bench() {
  int fd = open(DAVEOS_SVCBENCH_PATH, O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  return fd;
}

int payload() {
  constexpr size_t kMax = DAVEOS_SVCBENCH_MAX;
  static uint8_t out[kMax + 4096];
  static uint8_t in[kMax + 4096];
  /* Several callers at once, each with its own file and data. */
  pid_t pids[4];
  for (int who = 0; who < 4; who++) {
    pids[who] = fork();
    CHECK(pids[who] >= 0);
    if (pids[who] != 0) {
      continue;
    }
    int fd = open_bench();
    for (int round = 0; round < 20; round++) {
      for (size_t n : {size_t{1}, size_t{63}, size_t{1500}, size_t{4096},
                       size_t{4097}, size_t{16385}, kMax - 1, kMax}) {
        const size_t shift = static_cast<size_t>(round) % 9; /* alignment */
        for (size_t i = 0; i < n; i++) {
          out[shift + i] = static_cast<uint8_t>(i * 7 + i / 251 + round + who);
        }
        memset(in, 0xee, sizeof(in));
        CHECK(write(fd, out + shift, n) == static_cast<ssize_t>(n));
        CHECK(read(fd, in + shift, n) == static_cast<ssize_t>(n));
        CHECK(memcmp(in + shift, out + shift, n) == 0);
        CHECK(in[shift + n] == 0xee);
      }
    }
    close(fd);
    _exit(0);
  }
  for (pid_t pid : pids) {
    reap(pid, 0);
  }

  int fd = open_bench();
  CHECK(write(fd, out, sizeof(out)) == static_cast<ssize_t>(kMax));
  CHECK(read(fd, in, sizeof(in)) == static_cast<ssize_t>(kMax));
  CHECK(write(fd, out, 10) == 10);
  CHECK(read(fd, in, 4096) == 10);
  /* Bad and half-bad buffers, which must not cost the driver anything. */
  auto* map = static_cast<uint8_t*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  CHECK(map != MAP_FAILED);
  memset(map, 1, 8192);
  CHECK(munmap(map + 4096, 4096) == 0);
  for (int i = 0; i < 100; i++) {
    CHECK(write(fd, map, 8192) == -1 && errno == EFAULT);
    CHECK(write(fd, out, 8192) == 8192);
    CHECK(read(fd, map, 8192) == -1 && errno == EFAULT);
  }
  /* The kernel fills these while the driver is running: pages that do not
   * exist yet, pages shared with a child, and pages that are read-only. */
  CHECK(write(fd, out, 16384) == 16384);
  auto* fresh = static_cast<uint8_t*>(mmap(nullptr, 16384,
                                           PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  CHECK(fresh != MAP_FAILED);
  CHECK(read(fd, fresh, 16384) == 16384);
  CHECK(memcmp(fresh, out, 16384) == 0);
  memset(fresh, 0x77, 16384);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    CHECK(read(fd, fresh, 16384) == 16384);
    CHECK(memcmp(fresh, out, 16384) == 0);
    _exit(0);
  }
  reap(pid, 0);
  for (int i = 0; i < 16384; i++) {
    CHECK(fresh[i] == 0x77);
  }
  CHECK(mprotect(fresh, 16384, PROT_READ) == 0);
  CHECK(read(fd, fresh, 16384) == -1 && errno == EFAULT);
  CHECK(fresh[0] == 0x77);
  CHECK(munmap(fresh, 16384) == 0);
  close(fd);
  printf("service_demo: payload PASS\n");
  return 0;
}

int bulk(const char* label) {
  struct Shared {
    volatile int go;
    volatile int stop;
    uint64_t ops[8];
    uint64_t busy[8]; /* EAGAIN */
  };
  auto* shared = static_cast<Shared*>(mmap(nullptr, sizeof(Shared),
                                           PROT_READ | PROT_WRITE,
                                           MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  CHECK(shared != MAP_FAILED);
  static uint8_t buf[DAVEOS_SVCBENCH_MAX];
  memset(buf, 1, sizeof(buf));
  for (int callers : {1, 8}) {
    for (bool writing : {true, false}) {
      for (size_t size : {64, 1500, 4096, 16384, 65536}) {
        memset(shared, 0, sizeof(*shared));
        pid_t pids[8];
        for (int c = 0; c < callers; c++) {
          pids[c] = fork();
          CHECK(pids[c] >= 0);
          if (pids[c] != 0) {
            continue;
          }
          memset(buf, c, sizeof(buf)); /* private pages before timing */
          int fd = open_bench();
          while (shared->go == 0) {
            usleep(1000);
          }
          uint64_t ops = 0;
          uint64_t busy = 0;
          while (shared->stop == 0) {
            const ssize_t n = writing ? write(fd, buf, size)
                                      : read(fd, buf, size);
            if (n == static_cast<ssize_t>(size)) {
              ops++;
            } else {
              CHECK(n < 0 && errno == EAGAIN);
              busy++;
              usleep(1000);
            }
          }
          shared->ops[c] = ops;
          shared->busy[c] = busy;
          _exit(0);
        }
        usleep(20000);
        const long long ticks0 = cpu_busy_ticks();
        const uint64_t begin = now_ns();
        shared->go = 1;
        usleep(300000);
        shared->stop = 1;
        for (int c = 0; c < callers; c++) {
          reap(pids[c], 0);
        }
        const uint64_t ns = now_ns() - begin;
        const long long ticks = cpu_busy_ticks() - ticks0;
        uint64_t ops = 0;
        uint64_t busy = 0;
        for (int c = 0; c < callers; c++) {
          ops += shared->ops[c];
          busy += shared->busy[c];
        }
        CHECK(ops > 0);
        const uint64_t bytes = ops * size;
        printf("bulk %s %s callers=%d size=%u us/op=%llu.%02llu MB/s=%llu "
               "cpu_us/op=%llu.%01llu busy=%llu\n",
               label, writing ? "write" : "read", callers,
               static_cast<unsigned>(size),
               static_cast<unsigned long long>(ns / ops / 1000),
               static_cast<unsigned long long>(ns / ops % 1000 / 10),
               static_cast<unsigned long long>(bytes * 1000 / ns),
               static_cast<unsigned long long>(ticks * 10000 / ops),
               static_cast<unsigned long long>(ticks * 100000 / ops % 10),
               static_cast<unsigned long long>(busy));
        fflush(stdout);
      }
    }
  }
  return 0;
}

void test_hw_grants() {
  auto ep_ioctl = [](int fd, uint32_t req, void* arg) -> int {
    long r = syscall(SYS_ioctl, fd, static_cast<long>(req), arg);
    if (r < 0) {
      errno = static_cast<int>(-r);
      return -1;
    }
    return static_cast<int>(r);
  };
  int binding = service::bind(DAVEOS_SERVICE_CLASS_BENCH, g_transport);
  CHECK(binding >= 0);
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);

  /* 1. Mediated sub-page MMIO (grant 0: 0x200-byte virtio-mmio slot 0). */
  DaveosServiceMmioRw rw{0, 0, 4, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_RW, &rw) == 0);
  CHECK(rw.value == 0x74726976u); /* "virt" magic */

  /* Sub-page grant cannot be mapped raw. */
  DaveosServiceMmioMap mm{0, 0, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_MAP, &mm) == -1 && errno == EPERM);

  /* Out-of-bounds offset, unaligned width, and write to read-only grant fail. */
  DaveosServiceMmioRw oob{0, 0x200, 4, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_RW, &oob) == -1 &&
        (errno == ENOTTY || errno == EINVAL));
  DaveosServiceMmioRw unaligned{0, 2, 4, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_RW, &unaligned) == -1 &&
        (errno == ENOTTY || errno == EINVAL));
  DaveosServiceMmioRw bad_write{0, 0, 4, 1, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_RW, &bad_write) == -1 &&
        errno == EPERM);

  /* 2. Full-page Device-nGnRnE MMIO map (grant 1), fork non-inheritance,
   *    non-exec enforcement, and revocation. */
  mm = {1, 0, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_MAP, &mm) == 0);
  CHECK(mm.va != 0 && mm.size == 4096);
  const volatile uint32_t* regs = reinterpret_cast<const volatile uint32_t*>(mm.va);
  CHECK(regs[0] == 0x74726976u);
  /* Duplicate map rejected. */
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_MAP, &mm) == -1 && errno == EBUSY);
  /* Device MMIO is mapped R/O, and cannot be made executable. */
  CHECK(mprotect(reinterpret_cast<void*>(mm.va), mm.size, PROT_READ) == 0);
  CHECK(mprotect(reinterpret_cast<void*>(mm.va), mm.size,
                 PROT_READ | PROT_EXEC) == -1);
  /* Forked child must NOT inherit device MMIO. */
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    CHECK(mprotect(reinterpret_cast<void*>(mm.va), mm.size, PROT_READ) == -1);
    _exit(0);
  }
  reap(child, 0);

  /* 3. IRQ attach, duplicate check, ack, and revocation. */
  DaveosServiceIrqAttach ia{0, -1};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_IRQ_ATTACH, &ia) == 0);
  CHECK(ia.event_fd >= 0);
  DaveosServiceIrqAttach ia_dup{0, -1};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_IRQ_ATTACH, &ia_dup) == -1 &&
        errno == EBUSY);
  DaveosServiceIrqAttach ia_bad{99, -1};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_IRQ_ATTACH, &ia_bad) == -1 &&
        (errno == ENOTTY || errno == EINVAL));
  uint32_t irq_id = 0;
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_IRQ_ACK, &irq_id) == 0);
  close(ia.event_fd);

  /* 4. Mediated DMA buffer grants (never exposes PA; quiesced free). */
  DaveosServiceDmaAlloc da{8192, DAVEOS_SERVICE_DMA_BIDIR, 0, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_DMA_ALLOC, &da) == 0);
  CHECK(da.handle != 0 && da.va != 0);
  auto* dma = reinterpret_cast<uint8_t*>(da.va);
  memset(dma, 0x3c, 8192);
  CHECK(dma[0] == 0x3c && dma[8191] == 0x3c);
  DaveosServiceDmaFree df{da.handle, 1};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_DMA_FREE, &df) == 0);

  /* 4b. Mediated read/write on the last virtio slot (grant 2): the shape a
   * userspace virtio driver gets. The slot is unused, so only the ioctl
   * result is checked, never the value an empty slot reads back. */
  DaveosServiceMmioRw slot_rw{2, 0, 4, 1, 0xdeadbeef};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_RW, &slot_rw) == 0);
  slot_rw.is_write = 0;
  slot_rw.value = 0;
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_RW, &slot_rw) == 0);
  DaveosServiceMmioMap slot_map{2, 0, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_MAP, &slot_map) == -1 &&
        errno == EPERM);
  DaveosServiceMmioRw slot_oob{2, 0x200, 4, 0, 0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_MMIO_RW, &slot_oob) == -1 &&
        (errno == ENOTTY || errno == EINVAL));

  /* 5. Pinmux info and claims, released on revocation. */
  DaveosServicePinmuxInfo pi{1234};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_PINMUX_INFO, &pi) == 0);
  CHECK(pi.reserved_mask == 0); /* QEMU has no Pi 4 UART0 GPIO reservation */
  DaveosServicePinmuxClaim pc{0xc}; /* GPIO 2/3, as i2c.ko claims */
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_PINMUX_CLAIM, &pc) == 0);
  pi = {0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_PINMUX_INFO, &pi) == 0);
  CHECK(pi.reserved_mask == 0xc);
  DaveosServicePinmuxClaim dup{1ull << 3};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_PINMUX_CLAIM, &dup) == -1 &&
        errno == EBUSY);
  DaveosServicePinmuxClaim more{1ull << 9};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_PINMUX_CLAIM, &more) == 0);
  pi = {0};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_PINMUX_INFO, &pi) == 0);
  CHECK(pi.reserved_mask == (0xc | (1ull << 9)));

  /* 6. Revocation: closing the endpoint unmaps MMIO and unregisters IRQ. */
  close(ep);
  CHECK(mprotect(reinterpret_cast<void*>(mm.va), mm.size, PROT_READ) == -1);

  /* New endpoint can re-attach the revoked IRQ, and the pinmux claims
   * were released with the old endpoint. */
  ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  pi = {1234};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_PINMUX_INFO, &pi) == 0);
  CHECK(pi.reserved_mask == 0);
  ia = {0, -1};
  CHECK(ep_ioctl(ep, DAVEOS_SERVICE_IOC_IRQ_ATTACH, &ia) == 0);
  close(ia.event_fd);
  close(ep);
  close(binding);
  printf("service_demo: hw_grants PASS\n");
}

/* The mask i2c.ko (GPIO 2/3) and spi.ko (GPIO 7-11) claim on QEMU, where
 * the board itself reserves nothing. */
constexpr uint64_t kBusPinMask = 0xc | (UINT64_C(0x1f) << 7);

/* Kernel-side pinmux state, for the module coordination checks. */
int pinmux(const char* expect) {
  int binding = service::bind(DAVEOS_SERVICE_CLASS_BENCH);
  CHECK(binding >= 0);
  int ep = service::make_endpoint(binding);
  CHECK(ep >= 0);
  DaveosServicePinmuxInfo pi{};
  long rc = syscall(SYS_ioctl, ep,
                    static_cast<long>(DAVEOS_SERVICE_IOC_PINMUX_INFO), &pi);
  CHECK(rc == 0);
  if (strcmp(expect, "claimed") == 0) {
    CHECK(pi.reserved_mask == kBusPinMask);
  } else {
    CHECK(pi.reserved_mask == 0);
  }
  close(ep);
  close(binding);
  printf("service_demo: pinmux %s PASS\n", expect);
  return 0;
}

/* gpiod honours claims made after it started: line 2 is refused while the
 * bus modules hold it, line 5 always works. Needs gpiod as the backend. */
int pinmux_gpio(const char* expect) {
  int fd = open_node();
  CHECK(fd >= 0);
  DaveosGpioConfig cfg{2, DAVEOS_GPIO_LINE_INPUT};
  const int rc = gpio(fd, DAVEOS_GPIO_SET_CONFIG, &cfg);
  if (strcmp(expect, "claimed") == 0) {
    CHECK(rc == -EBUSY);
  } else {
    CHECK(rc == 0);
  }
  cfg = {5, DAVEOS_GPIO_LINE_INPUT};
  CHECK(gpio(fd, DAVEOS_GPIO_SET_CONFIG, &cfg) == 0);
  close(fd);
  printf("service_demo: pinmuxgpiod %s PASS\n", expect);
  return 0;
}

int faults() {
  test_admission();
  test_hw_grants();
  test_payload_replies();
  int binding = service::bind(DAVEOS_SERVICE_CLASS_GPIO, g_transport);
  CHECK(binding >= 0);
  g_binding = binding;
  test_replies(binding);
  test_open_limit(binding);
  test_interrupts(binding);
  test_restarts(binding);
  test_reply_fuzz(binding);
  if (!on_pipe()) {
    test_bad_slots(binding);
    test_channel_fuzz(binding);
  } else {
    test_close_while_waiting();
  }
  test_replies(binding); /* still in order after all that */
  test_timeout(binding);
  close(binding);
  printf("service_demo: faults %s PASS\n", on_pipe() ? "pipe" : "subspace");
  return 0;
}

void net_check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "service_demo: net FAIL: %s (errno=%d)\n", what, errno);
    _exit(1);
  }
}

/* CPU time and wall time, in milliseconds. */
int64_t clock_ms(clockid_t id) {
  timespec ts{};
  clock_gettime(id, &ts);
  return int64_t{ts.tv_sec} * 1000 + ts.tv_nsec / 1000000;
}

/* Run |act| in another process after a delay. */
template <class Act>
pid_t later(Act&& act) {
  pid_t pid = fork();
  net_check(pid >= 0, "fork");
  if (pid == 0) {
    usleep(200000);
    act();
    _exit(0);
  }
  return pid;
}

void join(pid_t pid) {
  int status = 0;
  net_check(waitpid(pid, &status, 0) == pid && status == 0, "helper");
}

void on_alarm_signal(int) {}

void udp_blocking(int server, int client, const sockaddr_in& addr) {
  char buf[16];
  pid_t pid = later([&] {
    net_check(sendto(client, "dg", 2, 0,
                     reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 2,
              "late sendto");
  });
  net_check(recvfrom(server, buf, sizeof(buf), 0, nullptr, nullptr) == 2 &&
                memcmp(buf, "dg", 2) == 0,
            "blocking recvfrom");
  join(pid);

  net_check(recvfrom(server, buf, sizeof(buf), MSG_DONTWAIT, nullptr, nullptr) < 0 &&
                errno == EAGAIN,
            "MSG_DONTWAIT");
  timeval tv{0, 200000};
  net_check(setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0,
            "SO_RCVTIMEO");
  const int64_t start = clock_ms(CLOCK_MONOTONIC);
  net_check(recvfrom(server, buf, sizeof(buf), 0, nullptr, nullptr) < 0 &&
                errno == EAGAIN,
            "receive timeout");
  const int64_t waited = clock_ms(CLOCK_MONOTONIC) - start;
  net_check(waited >= 150 && waited < 2000, "receive timeout length");
}

/* Calls that must sleep until something happens on the socket. */
void tcp_blocking(int listener, const sockaddr_in& addr, bool netd) {
  auto* sa = reinterpret_cast<const sockaddr*>(&addr);
  char buf[16];

  /* A connection that arrives while accept() sleeps, then data, then EOF. */
  const int64_t cpu = clock_ms(CLOCK_PROCESS_CPUTIME_ID);
  const int64_t start = clock_ms(CLOCK_MONOTONIC);
  pid_t pid = later([&] {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    net_check(connect(c, sa, sizeof(addr)) == 0, "late connect");
    usleep(200000);
    net_check(write(c, "late", 4) == 4, "late write");
    usleep(200000);
    /* The in-kernel TCP sends a reset for a bare close(). */
    net_check(shutdown(c, SHUT_WR) == 0, "late shutdown");
    usleep(100000);
  });
  int s = accept(listener, nullptr, nullptr);
  net_check(s >= 0, "blocking accept");
  net_check(clock_ms(CLOCK_MONOTONIC) - start >= 150, "accept waited");
  net_check(read(s, buf, sizeof(buf)) == 4 && memcmp(buf, "late", 4) == 0,
            "blocking read");
  net_check(read(s, buf, sizeof(buf)) == 0, "blocking read at close");
  net_check(clock_ms(CLOCK_MONOTONIC) - start >= 550, "reads waited");
  net_check(clock_ms(CLOCK_PROCESS_CPUTIME_ID) - cpu < 200, "waits were idle");
  join(pid);
  close(s);

  /* The same through poll() with no timeout. */
  pid = later([&] {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    net_check(connect(c, sa, sizeof(addr)) == 0, "late connect for poll");
  });
  pollfd p{listener, POLLIN, 0};
  net_check(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN) != 0,
            "poll wakes for a connection");
  s = accept(listener, nullptr, nullptr);
  net_check(s >= 0, "accept after poll");
  join(pid);
  close(s);

  /* A signal ends the wait. */
  struct sigaction act{};
  act.sa_handler = on_alarm_signal;
  sigaction(SIGUSR1, &act, nullptr);
  const pid_t self = getpid();
  pid = later([&] { kill(self, SIGUSR1); });
  net_check(accept(listener, nullptr, nullptr) < 0 && errno == EINTR,
            "accept interrupted");
  join(pid);

  if (!netd) {
    return; /* the in-kernel TCP lets only one thread sleep in accept() */
  }

  /* A client that exits without a word is an end-of-file. */
  pid = later([&] {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    net_check(connect(c, sa, sizeof(addr)) == 0, "connect and exit");
    usleep(100000);
  });
  s = accept(listener, nullptr, nullptr);
  net_check(s >= 0 && read(s, buf, sizeof(buf)) == 0, "read at client exit");
  join(pid);
  close(s);

  /* More sleeping calls than the kernel's request table holds, and threads
   * that are torn down in one. The listener must keep working. */
  constexpr int kSleepers = 40;
  pid_t sleepers[kSleepers];
  for (pid_t& child : sleepers) {
    child = fork();
    net_check(child >= 0, "fork sleeper");
    if (child == 0) {
      (void)accept(listener, nullptr, nullptr);
      _exit(0);
    }
  }
  pid_t threaded = fork();
  net_check(threaded >= 0, "fork threaded");
  if (threaded == 0) {
    pthread_t t;
    pthread_create(
        &t, nullptr,
        [](void* fd) -> void* {
          (void)accept(*static_cast<int*>(fd), nullptr, nullptr);
          return nullptr;
        },
        &listener);
    usleep(100000);
    _exit(0);
  }
  int status = 0;
  net_check(waitpid(threaded, &status, 0) == threaded && status == 0,
            "exit with a thread in accept");
  usleep(200000);
  for (pid_t child : sleepers) {
    net_check(kill(child, SIGKILL) == 0, "kill sleeper");
    net_check(waitpid(child, &status, 0) == child, "reap sleeper");
    net_check(WIFSIGNALED(status), "sleeper was still asleep");
  }
  int c = socket(AF_INET, SOCK_STREAM, 0);
  net_check(connect(c, sa, sizeof(addr)) == 0, "connect after sleepers");
  s = accept(listener, nullptr, nullptr);
  net_check(s >= 0, "accept after sleepers");
  close(s);
  close(c);
}

enum class TcpMode { Kernel, Netd, Stopped };

int net_sockets(TcpMode mode) {
  auto check = net_check;
  if (mode == TcpMode::Stopped) {
    check(socket(AF_INET, SOCK_STREAM, 0) == -1, "TCP available without netd");
    check(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) == -1,
          "explicit TCP available without netd");
    check(socket(AF_INET, SOCK_DGRAM, 0) == -1, "UDP available without netd");
    check(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP) == -1,
          "explicit UDP available without netd");
    printf("service_demo: net (stopped) PASS\n");
    return 0;
  }
  /* 1. UDP bind + getsockname + sendto + poll + recvfrom */
  int u_srv = socket(AF_INET, SOCK_DGRAM, 0);
  // drvd can have a new child before it registers the NET endpoint.
  if (mode == TcpMode::Netd) {
    for (int i = 0; i < 200 && u_srv < 0 && errno == ENOENT; ++i) {
      usleep(10000);
      u_srv = socket(AF_INET, SOCK_DGRAM, 0);
    }
  }
  check(u_srv >= 0, "udp srv socket");
  struct sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = htons(0);
  check(bind(u_srv, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) == 0,
        "udp bind");
  socklen_t slen = sizeof(sa);
  check(getsockname(u_srv, reinterpret_cast<struct sockaddr*>(&sa), &slen) == 0,
        "udp getsockname");
  check(ntohs(sa.sin_port) != 0, "udp ephemeral port");

  int u_cli = socket(AF_INET, SOCK_DGRAM, 0);
  check(u_cli >= 0, "udp cli socket");
  const char* msg = "hello-udp";
  ssize_t n = sendto(u_cli, msg, strlen(msg), 0,
                     reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa));
  check(n == static_cast<ssize_t>(strlen(msg)), "udp sendto");

  struct pollfd pfd{u_srv, POLLIN, 0};
  check(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN), "udp poll");

  char buf[64]{};
  struct sockaddr_in from{};
  socklen_t flen = sizeof(from);
  n = recvfrom(u_srv, buf, sizeof(buf), 0,
               reinterpret_cast<struct sockaddr*>(&from), &flen);
  check(n == static_cast<ssize_t>(strlen(msg)) && memcmp(buf, msg, n) == 0,
        "udp recvfrom");
  check(ntohs(from.sin_port) != 0, "udp src port");
  udp_blocking(u_srv, u_cli, sa);
  close(u_cli);
  close(u_srv);

  /* 2. TCP bind + listen + connect + accept + write/read + getpeername + EOF */
  int t_lst = socket(AF_INET, SOCK_STREAM, 0);
  check(t_lst >= 0, "tcp listen socket");
  struct sockaddr_in tsa{};
  tsa.sin_family = AF_INET;
  tsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  tsa.sin_port = htons(0);
  check(bind(t_lst, reinterpret_cast<struct sockaddr*>(&tsa), sizeof(tsa)) == 0,
        "tcp bind");
  slen = sizeof(tsa);
  check(getsockname(t_lst, reinterpret_cast<struct sockaddr*>(&tsa), &slen) ==
            0,
        "tcp getsockname");
  check(listen(t_lst, 4) == 0, "tcp listen");

  int t_cli = socket(AF_INET, SOCK_STREAM, 0);
  check(t_cli >= 0, "tcp cli socket");
  check(connect(t_cli, reinterpret_cast<struct sockaddr*>(&tsa), sizeof(tsa)) ==
            0,
        "tcp connect");

  struct sockaddr_in peer{};
  socklen_t plen = sizeof(peer);
  int t_srv =
      accept(t_lst, reinterpret_cast<struct sockaddr*>(&peer), &plen);
  check(t_srv >= 0, "tcp accept");
  check(ntohs(peer.sin_port) != 0, "tcp accept peer port");

  struct sockaddr_in cpeer{};
  socklen_t cplen = sizeof(cpeer);
  check(getpeername(t_cli, reinterpret_cast<struct sockaddr*>(&cpeer),
                    &cplen) == 0,
        "tcp getpeername");
  check(cpeer.sin_port == tsa.sin_port, "tcp peer port match");

  const char* tmsg = "hello-netd-tcp";
  check(write(t_cli, tmsg, strlen(tmsg)) ==
            static_cast<ssize_t>(strlen(tmsg)),
        "tcp write");
  memset(buf, 0, sizeof(buf));
  n = read(t_srv, buf, sizeof(buf));
  check(n == static_cast<ssize_t>(strlen(tmsg)) && memcmp(buf, tmsg, n) == 0,
        "tcp read");

  check(shutdown(t_cli, SHUT_WR) == 0, "tcp shutdown");
  check(read(t_srv, buf, sizeof(buf)) == 0, "tcp eof");

  close(t_srv);
  close(t_cli);

  tcp_blocking(t_lst, tsa, mode == TcpMode::Netd);
  close(t_lst);
  printf("service_demo: net PASS\n");
  return 0;
}

int ext4_ops(const char* root, bool create) {
  CHECK(chdir(root) == 0);
  struct stat st{}, parent{};
  constexpr char target[] =
      "right/child/../../right/child/../../right/child/../../right/result";
  if (create) {
    CHECK(mkdir("left", 0755) == 0 && mkdir("right", 0755) == 0);
    CHECK(mkdir("left/child", 0755) == 0);
    CHECK(rename("left", "left/child/loop") == -1);
    int dir = open("left/child", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    CHECK(rename("left/child", "right/child") == -1 && errno == EBUSY);
    CHECK(close(dir) == 0);
    CHECK(mkdir("right/child", 0755) == 0);
    CHECK(rename("left/child", "right/child") == 0);
    CHECK(rmdir("right") == -1 && rmdir("left") == 0);

    int fd = open("source", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "text", 4) == 4);
    CHECK(link("source", "alias") == 0 && link("source", "alias") == -1);
    CHECK(rename("alias", "source") == 0);
    CHECK(fstat(fd, &st) == 0 && st.st_nlink == 2);
    CHECK(unlink("source") == 0);
    CHECK(unlink("alias") == -1 && errno == EBUSY);
    int victim = open("right/result", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(victim >= 0 && write(victim, "old", 3) == 3);
    CHECK(rename("alias", "right/result") == -1 && errno == EBUSY);
    CHECK(stat("right/result", &st) == 0 && st.st_size == 3);
    CHECK(close(victim) == 0 && rename("alias", "right/result") == 0);
    CHECK(unlink("right/result") == -1 && errno == EBUSY);
    CHECK(fchmod(fd, 0640) == 0 && fchown(fd, 123, 456) == 0);
    const timespec times[] = {{12345, 678}, {98765, 4321}};
    CHECK(futimens(fd, times) == 0 && fsync(fd) == 0 && close(fd) == 0);
    CHECK(symlink("right/result", "short") == 0 && symlink(target, "long") == 0);
    CHECK(symlink("missing", "dangling") == 0 && unlink("dangling") == 0);
    CHECK(link("right/result", "gone") == 0 && unlink("gone") == 0);
    CHECK(rename("right/result", "right/child") == -1);
    CHECK(link("right/result", "/tmp/outside") == -1);
  }
  CHECK(stat("right", &parent) == 0 && parent.st_nlink == 3);
  CHECK(stat("right/child/..", &st) == 0 && st.st_ino == parent.st_ino);
  CHECK(stat("right/result", &st) == 0 && st.st_nlink == 1 && st.st_size == 4);
  CHECK((st.st_mode & 0777) == 0640 && st.st_uid == 123 && st.st_gid == 456);
  CHECK(st.st_atim.tv_sec == 12345 && st.st_atim.tv_nsec == 678);
  CHECK(st.st_mtim.tv_sec == 98765 && st.st_mtim.tv_nsec == 4321);
  char buf[sizeof(target)];
  CHECK(readlink("long", buf, sizeof(buf)) == sizeof(target) - 1);
  CHECK(memcmp(buf, target, sizeof(target) - 1) == 0);
  int fd = open("short", O_RDONLY);
  CHECK(fd >= 0 && read(fd, buf, 4) == 4 && memcmp(buf, "text", 4) == 0);
  CHECK(close(fd) == 0);
  CHECK(stat("left", &st) == -1 && stat("alias", &st) == -1);
  if (!create) {
    CHECK(unlink("short") == 0 && unlink("long") == 0);
    CHECK(unlink("right/result") == 0 && rmdir("right/child") == 0);
    CHECK(rmdir("right") == 0);
  }
  return 0;
}

int ext4_pager() {
  // AdAstra is executing with deferred text. Test idempotent changes so
  // even a regression cannot corrupt the executable.
  int text = open("/bin/adastra", O_RDWR);
  struct stat st{};
  char header;
  CHECK(text >= 0 && fstat(text, &st) == 0 && pread(text, &header, 1, 0) == 1);
  CHECK(pwrite(text, &header, 1, 0) == -1 && errno == EAGAIN);
  CHECK(ftruncate(text, st.st_size) == -1 && errno == EAGAIN);
  CHECK(close(text) == 0);
  int fd = open("/root-pager", O_CREAT | O_RDWR | O_EXCL, 0600);
  CHECK(fd >= 0 && pwrite(fd, "A", 1, 0) == 1 && pwrite(fd, "B", 1, 4096) == 1);
  auto* p = static_cast<char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE, fd, 0));
  CHECK(p != MAP_FAILED);
  // Each syscall needs a new private fault through its own endpoint.
  CHECK(pwrite(fd, p, 1, 1) == 1);
  CHECK(pread(fd, p + 4096, 1, 1) == 1 && p[4096] == 'A');
  char byte;
  CHECK(pread(fd, &byte, 1, 4096) == 1 && byte == 'B');
  CHECK(munmap(p, 8192) == 0 && close(fd) == 0 && unlink("/root-pager") == 0);
  CHECK(rename("/tmp", "/moved-tmp") == -1 && errno == EBUSY);
  return 0;
}

int loop_image(const char* path, const char* alias) {
  int loop = open("/dev/loop0", O_RDWR);
  int other = open("/dev/loop1", O_RDWR);
  int source = open(path, O_RDWR);
  int old = open(alias, O_RDWR);
  CHECK(loop >= 0 && other >= 0 && source >= 0 && old >= 0);
  auto attach = [](int dev, int fd) {
    return syscall(SYS_ioctl, dev, static_cast<long>(DAVEOS_LOOP_SET_FD),
                   static_cast<long>(fd));
  };
  // A cached alias must prevent the initial grant, even on the kernel
  // root where a second lookup creates a different vnode.
  void* shared = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, old, 0);
  CHECK(shared != MAP_FAILED && attach(loop, source) == -EBUSY);
  CHECK(munmap(shared, 4096) == 0 && close(old) == 0 && close(source) == 0);
  source = open(path, O_RDWR);
  old = open(alias, O_RDWR);
  CHECK(source >= 0 && old >= 0 && attach(loop, source) == 0);
  CHECK(close(source) == 0 && attach(other, old) == -EBUSY);
  CHECK(pwrite(old, "x", 1, 0) == -1 && errno == EBUSY);
  CHECK(ftruncate(old, 0) == -1 && errno == EBUSY);
  CHECK(open(alias, O_WRONLY | O_TRUNC) == -1 && errno == EBUSY);
  CHECK(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, old, 0) ==
        MAP_FAILED && errno == EBUSY);
  CHECK(write(loop, "loop", 4) == 4 && fsync(loop) == 0);
  char data[4]{};
  CHECK(pread(old, data, 4, 0) == 4 && memcmp(data, "loop", 4) == 0);
  CHECK(syscall(SYS_ioctl, loop, static_cast<long>(DAVEOS_LOOP_CLR_FD), 0L) == 0);
  CHECK(pwrite(old, "free", 4, 0) == 4);
  CHECK(close(old) == 0 && close(other) == 0 && close(loop) == 0);
  return 0;
}

int ext4_shared() {
  int fd1 = open("/root-shared", O_CREAT | O_RDWR | O_TRUNC, 0600);
  CHECK(fd1 >= 0 && ftruncate(fd1, 8192) == 0);
  CHECK(pwrite(fd1, "init", 4, 0) == 4 && pwrite(fd1, "tail", 4, 4096) == 4);
  int fd2 = open("/root-shared", O_RDWR);
  CHECK(fd2 >= 0);

  auto* p1 = static_cast<char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, fd1, 0));
  auto* p2 = static_cast<char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, fd2, 0));
  CHECK(p1 != MAP_FAILED && p2 != MAP_FAILED);

  // Store via mapping 1 must be visible in mapping 2 and via pread on fd2.
  memcpy(p1, "SHARED-PERSIST", 14);
  CHECK(memcmp(p2, "SHARED-PERSIST", 14) == 0);
  char buf[32]{};
  CHECK(pread(fd2, buf, 14, 0) == 14 && memcmp(buf, "SHARED-PERSIST", 14) == 0);

  // pwrite on fd2 must be visible in mapping 1 immediately.
  CHECK(pwrite(fd2, "PAGE2!", 6, 4096) == 6);
  CHECK(memcmp(p1 + 4096, "PAGE2!", 6) == 0);

  // Truncate and msync, then unmap and reopen to verify writeback to ext4d.
  CHECK(ftruncate(fd2, 4102) == 0);
  CHECK(msync(p1, 8192, MS_SYNC) == 0);
  CHECK(munmap(p1, 8192) == 0 && munmap(p2, 8192) == 0);
  CHECK(close(fd1) == 0 && close(fd2) == 0);

  int fd3 = open("/root-shared", O_RDONLY);
  struct stat st{};
  CHECK(fd3 >= 0 && fstat(fd3, &st) == 0 && st.st_size == 4102);
  memset(buf, 0, sizeof(buf));
  CHECK(pread(fd3, buf, 14, 0) == 14 && memcmp(buf, "SHARED-PERSIST", 14) == 0);
  memset(buf, 0, sizeof(buf));
  CHECK(pread(fd3, buf, 6, 4096) == 6 && memcmp(buf, "PAGE2!", 6) == 0);
  CHECK(close(fd3) == 0);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const char* mode = argc > 1 ? argv[1] : "";
  if (argc == 4 && strcmp(mode, "loop-image") == 0) return loop_image(argv[2], argv[3]);
  if (argc == 2 && strcmp(mode, "ext4-pager") == 0) return ext4_pager();
  if (argc == 2 && strcmp(mode, "ext4-shared") == 0) return ext4_shared();
  if (argc == 3 && (strcmp(mode, "ext4-ops") == 0 || strcmp(mode, "ext4-check") == 0))
    return ext4_ops(argv[2], strcmp(mode, "ext4-ops") == 0);
  if (argc == 3 && (strcmp(mode, "ext4-stale") == 0 || strcmp(mode, "ext4-root-loss") == 0)) {
    const bool root = strcmp(mode, "ext4-root-loss") == 0;
    int fd = atoi(argv[2]);
    struct stat st{};
    char byte;
    if (root) {
      // Tell the disposable boot script it can stop the driver. No exec
      // or opening another file is possible after that.
      CHECK(fstat(fd, &st) == 0);
      int ready = open("/run/loss-ready", O_CREAT | O_EXCL | O_WRONLY, 0600);
      CHECK(ready >= 0 && close(ready) == 0);
      for (int i = 0; i < 300 && fstat(fd, &st) == 0; ++i) usleep(10000);
    }
    CHECK(fstat(fd, &st) == -1 && errno == EIO);
    CHECK(pread(fd, &byte, 1, 0) == -1 && errno == EIO);
    CHECK(pwrite(fd, "!", 1, 0) == -1 && errno == EIO);
    CHECK(fsync(fd) == -1 && errno == EIO);
    if (root) printf("PASS-EXT4-ROOT-LOSS\n");
    return 0;
  }
  if (strcmp(mode, "ext4-full") == 0 && argc == 3) {
    static unsigned char data[4 * 4096];
    int fd = open(argv[2], O_RDWR);
    CHECK(fd >= 0);
    CHECK(pwrite(fd, data, sizeof(data), 0) == -1);
    CHECK(lseek(fd, 0, SEEK_END) == 0);
    CHECK(close(fd) == 0);
    return 0;
  }
  if (strcmp(mode, "ext4") == 0 && argc == 3) {
    static unsigned char data[196864], copy[sizeof(data)];
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = (i * 19 + (i >> 12)) & 255;
    int fd = open(argv[2], O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, data, sizeof(data)) == sizeof(data));
    CHECK(fsync(fd) == 0);
    CHECK(pread(fd, copy, sizeof(copy), 0) == sizeof(copy));
    CHECK(memcmp(data, copy, sizeof(data)) == 0);
    CHECK(ftruncate(fd, 65539) == 0);
    CHECK(pwrite(fd, "end", 3, 65536) == 3);
    CHECK(fsync(fd) == 0);
    CHECK(pread(fd, copy, sizeof(copy), 0) == 65539);
    CHECK(memcmp(data, copy, 65536) == 0 && memcmp(copy + 65536, "end", 3) == 0);
    CHECK(close(fd) == 0);
    return 0;
  }
  if (strcmp(mode, "execat") == 0 && (argc == 3 || argc == 4)) {
    const bool relative = argc == 4;
    int fd = open(argv[2], O_RDONLY | O_CLOEXEC | (relative ? O_DIRECTORY : 0));
    CHECK(fd >= 0);
    char* args[] = {relative ? argv[3] : argv[2], nullptr};
    char* env[] = {nullptr};
    CHECK(execveat(fd, relative ? argv[3] : "", args, env,
                   relative ? 0 : AT_EMPTY_PATH) == 0);
  }
  if (strcmp(mode, "device") == 0) {
    return device();
  }
  if (strcmp(mode, "bench") == 0 && argc > 2) {
    return bench(argv[2]);
  }
  if (strcmp(mode, "stale") == 0) {
    return stale();
  }
  if (strcmp(mode, "faults") == 0) {
    if (faults() != 0) {
      return 1;
    }
    g_transport = DAVEOS_SERVICE_TRANSPORT_PIPE;
    return faults();
  }
  if (strcmp(mode, "payload") == 0) {
    return payload();
  }
  if (strcmp(mode, "pinmux") == 0 && argc > 2) {
    return pinmux(argv[2]);
  }
  if (strcmp(mode, "pinmuxgpiod") == 0 && argc > 2) {
    return pinmux_gpio(argv[2]);
  }
  if (strcmp(mode, "bulk") == 0 && argc > 2) {
    return bulk(argv[2]);
  }
  if (strcmp(mode, "net") == 0) {
    if (argc == 2) return net_sockets(TcpMode::Kernel);
    if (argc == 3 && strcmp(argv[2], "netd") == 0) {
      return net_sockets(TcpMode::Netd);
    }
    if (argc == 3 && strcmp(argv[2], "stopped") == 0) {
      return net_sockets(TcpMode::Stopped);
    }
  }
  fprintf(stderr, "usage: service_demo device | bench <label> | stale | faults | "
                  "payload | bulk <label> | net [netd|stopped] | pinmux <claimed|clear> | "
                  "pinmuxgpiod <claimed|clear> | execat <path> [name] | "
                  "ext4 <path> | ext4-full <path> | ext4-ops <dir> | ext4-check <dir> | "
                  "ext4-stale <fd> | ext4-pager | ext4-root-loss <fd>\n");
  return 2;
}
