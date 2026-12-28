/*
 * Cgroup v2 stress (TODO 337): slot reuse, hierarchy rules, concurrent
 * moves, pids/memory/cpu/io/cpuset limits, freeze, kill, clone3 into a
 * cgroup, and a cgroup-namespace view.
 */
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace {

constexpr uint64_t kCloneIntoCgroup = 0x200000000ULL;
constexpr size_t kChildStack = 64 * 1024;
constexpr const char* kRoot = "/sys/fs/cgroup/cgstress";

class UniqueFd {
 public:
  UniqueFd() = default;
  explicit UniqueFd(int fd) : fd_(fd) {}
  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;
  UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  UniqueFd& operator=(UniqueFd&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }
  ~UniqueFd() { reset(); }

  [[nodiscard]] int get() const { return fd_; }
  [[nodiscard]] explicit operator bool() const { return fd_ >= 0; }

  void reset() {
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
};

struct CloneArgs {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

struct Shared {
  volatile uint32_t go;
  volatile uint32_t stop;
  volatile uint32_t ticks;
  volatile uint32_t ready;
};

class CgroupStress {
 public:
  [[nodiscard]] int run() {
    if (auto st = setup(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_slot_reuse(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_hierarchy(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_pids(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_moves(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_freeze(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_cpu(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_memory(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_io(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_cpuset(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_clone_into(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_namespace(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_kill(); !st) {
      cleanup();
      return fail(st.error());
    }
    cleanup();
    printf("cgroup_stress ok\n");
    return 0;
  }

 private:
  static int fail(int code) {
    printf("cgroup_stress FAIL %d\n", code);
    return code;
  }

  static void rmdir_tree(const char* path) {
    (void)rmdir(path);
  }

  static void cleanup() {
    rmdir_tree("/sys/fs/cgroup/cgstress/a/b/c");
    rmdir_tree("/sys/fs/cgroup/cgstress/a/b");
    rmdir_tree("/sys/fs/cgroup/cgstress/a");
    rmdir_tree("/sys/fs/cgroup/cgstress/left");
    rmdir_tree("/sys/fs/cgroup/cgstress/right");
    rmdir_tree("/sys/fs/cgroup/cgstress/work");
    rmdir_tree("/sys/fs/cgroup/cgstress/churn");
    rmdir_tree(kRoot);
    const char disable[] = "-cpu -cpuset -io -memory -pids\n";
    UniqueFd fd(open("/sys/fs/cgroup/cgroup.subtree_control", O_WRONLY));
    if (fd) {
      (void)write(fd.get(), disable, sizeof(disable) - 1);
    }
  }

  [[nodiscard]] static std::expected<std::string, int> read_file(
      const char* path) {
    UniqueFd fd(open(path, O_RDONLY));
    if (!fd) {
      return std::unexpected(10);
    }
    std::array<char, 1024> buf{};
    ssize_t n = read(fd.get(), buf.data(), buf.size() - 1);
    if (n < 0) {
      return std::unexpected(11);
    }
    return std::string(buf.data(), static_cast<size_t>(n));
  }

  [[nodiscard]] static std::expected<void, int> write_file(
      const char* path, std::string_view text) {
    UniqueFd fd(open(path, O_WRONLY));
    if (!fd) {
      return std::unexpected(20);
    }
    if (write(fd.get(), text.data(), text.size()) !=
        static_cast<ssize_t>(text.size())) {
      return std::unexpected(21);
    }
    return {};
  }

  [[nodiscard]] static bool contains(std::string_view hay,
                                     std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
  }

  [[nodiscard]] static std::expected<void, int> move_self(const char* dir) {
    char pidbuf[16];
    int n = snprintf(pidbuf, sizeof(pidbuf), "%d\n", getpid());
    if (n <= 0) {
      return std::unexpected(22);
    }
    char path[96];
    snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
    return write_file(path, std::string_view(pidbuf, static_cast<size_t>(n)));
  }

  [[nodiscard]] static uint64_t parse_u64_line(std::string_view s) {
    uint64_t n = 0;
    for (char c : s) {
      if (c < '0' || c > '9') {
        break;
      }
      n = n * 10 + static_cast<uint64_t>(c - '0');
    }
    return n;
  }

  [[nodiscard]] static uint64_t field_u64(std::string_view text,
                                          std::string_view key) {
    size_t at = text.find(key);
    if (at == std::string_view::npos) {
      return 0;
    }
    at += key.size();
    return parse_u64_line(text.substr(at));
  }

  [[nodiscard]] static int64_t now_ms() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
      return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  }

  [[nodiscard]] static Shared* map_shared() {
    void* p = mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
      return nullptr;
    }
    auto* s = static_cast<Shared*>(p);
    s->go = 0;
    s->stop = 0;
    s->ticks = 0;
    s->ready = 0;
    return s;
  }

  [[nodiscard]] std::expected<void, int> setup() {
    if (mkdir(kRoot, 0755) != 0) {
      return std::unexpected(30);
    }
    if (!write_file("/sys/fs/cgroup/cgroup.subtree_control",
                    "+cpu +cpuset +io +memory +pids\n")) {
      return std::unexpected(31);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/cgroup.subtree_control",
                    "+cpu +cpuset +io +memory +pids\n")) {
      return std::unexpected(32);
    }
    auto ctl = read_file("/sys/fs/cgroup/cgstress/cgroup.controllers");
    if (!ctl || !contains(*ctl, "cpu") || !contains(*ctl, "memory") ||
        !contains(*ctl, "pids")) {
      return std::unexpected(33);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_slot_reuse() {
    for (int i = 0; i < 80; i++) {
      if (mkdir("/sys/fs/cgroup/cgstress/churn", 0755) != 0) {
        return std::unexpected(40);
      }
      auto max = read_file("/sys/fs/cgroup/cgstress/churn/pids.max");
      if (!max || *max != "max\n") {
        return std::unexpected(41);
      }
      if (rmdir("/sys/fs/cgroup/cgstress/churn") != 0) {
        return std::unexpected(42);
      }
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_hierarchy() {
    if (mkdir("/sys/fs/cgroup/cgstress/a", 0755) != 0 ||
        mkdir("/sys/fs/cgroup/cgstress/a/b", 0755) != 0 ||
        mkdir("/sys/fs/cgroup/cgstress/a/b/c", 0755) != 0) {
      return std::unexpected(50);
    }
    auto nested = read_file("/sys/fs/cgroup/cgstress/a/cgroup.controllers");
    if (!nested || !contains(*nested, "pids")) {
      return std::unexpected(51);
    }
    auto hidden = read_file("/sys/fs/cgroup/cgstress/a/b/cgroup.controllers");
    if (!hidden || contains(*hidden, "pids")) {
      return std::unexpected(69);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/cgroup.max.depth", "0\n")) {
      return std::unexpected(52);
    }
    if (mkdir("/sys/fs/cgroup/cgstress/too-deep", 0755) == 0) {
      (void)rmdir("/sys/fs/cgroup/cgstress/too-deep");
      return std::unexpected(53);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/cgroup.max.depth", "max\n")) {
      return std::unexpected(54);
    }
    if (mkdir("/sys/fs/cgroup/cgstress/work", 0755) != 0) {
      return std::unexpected(55);
    }
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(56);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(57);
      }
      for (;;) {
        pause();
      }
    }
    usleep(20000);
    if (write_file("/sys/fs/cgroup/cgstress/work/cgroup.subtree_control",
                   "+pids\n")) {
      (void)kill(child, SIGKILL);
      (void)waitpid(child, nullptr, 0);
      return std::unexpected(58);
    }
    if (rmdir("/sys/fs/cgroup/cgstress/work") == 0) {
      (void)kill(child, SIGKILL);
      (void)waitpid(child, nullptr, 0);
      return std::unexpected(59);
    }
    (void)kill(child, SIGKILL);
    if (waitpid(child, nullptr, 0) != child) {
      return std::unexpected(60);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/work/cgroup.subtree_control",
                    "+pids\n")) {
      return std::unexpected(61);
    }
    if (mkdir("/sys/fs/cgroup/cgstress/work/leaf", 0755) != 0) {
      return std::unexpected(62);
    }
    pid_t moved = fork();
    if (moved < 0) {
      return std::unexpected(63);
    }
    if (moved == 0) {
      _exit(move_self("/sys/fs/cgroup/cgstress/work") ? 64 : 0);
    }
    int status = 0;
    if (waitpid(moved, &status, 0) != moved || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(65);
    }
    if (rmdir("/sys/fs/cgroup/cgstress/work/leaf") != 0) {
      return std::unexpected(66);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/work/cgroup.subtree_control",
                    "-pids\n")) {
      return std::unexpected(67);
    }
    if (rmdir("/sys/fs/cgroup/cgstress/a/b/c") != 0 ||
        rmdir("/sys/fs/cgroup/cgstress/a/b") != 0 ||
        rmdir("/sys/fs/cgroup/cgstress/a") != 0) {
      return std::unexpected(68);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_pids() {
    if (!write_file("/sys/fs/cgroup/cgstress/work/pids.max", "1\n")) {
      return std::unexpected(70);
    }
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(71);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(72);
      }
      pid_t nested = fork();
      if (nested == 0) {
        _exit(73);
      }
      if (nested > 0) {
        (void)waitpid(nested, nullptr, 0);
        _exit(74);
      }
      _exit(errno == EAGAIN ? 0 : 75);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(76);
    }
    auto events = read_file("/sys/fs/cgroup/cgstress/work/pids.events");
    if (!events || field_u64(*events, "max ") == 0) {
      return std::unexpected(77);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/work/pids.max", "max\n")) {
      return std::unexpected(78);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_moves() {
    if (mkdir("/sys/fs/cgroup/cgstress/left", 0755) != 0 ||
        mkdir("/sys/fs/cgroup/cgstress/right", 0755) != 0) {
      return std::unexpected(80);
    }
    constexpr int kWorkers = 4;
    constexpr int kRounds = 20;
    pid_t pids[kWorkers]{};
    for (int i = 0; i < kWorkers; i++) {
      pid_t child = fork();
      if (child < 0) {
        return std::unexpected(81);
      }
      if (child == 0) {
        for (int r = 0; r < kRounds; r++) {
          const char* dest = (r & 1) ? "/sys/fs/cgroup/cgstress/right"
                                     : "/sys/fs/cgroup/cgstress/left";
          if (!move_self(dest)) {
            _exit(82);
          }
          char path[64];
          snprintf(path, sizeof(path), "/proc/self/cgroup");
          auto cg = read_file(path);
          const char* want = (r & 1) ? "0::/cgstress/right\n"
                                     : "0::/cgstress/left\n";
          if (!cg || *cg != want) {
            _exit(83);
          }
        }
        _exit(0);
      }
      pids[i] = child;
    }
    for (int i = 0; i < kWorkers; i++) {
      int status = 0;
      if (waitpid(pids[i], &status, 0) != pids[i] || !WIFEXITED(status) ||
          WEXITSTATUS(status) != 0) {
        return std::unexpected(84);
      }
    }
    auto left = read_file("/sys/fs/cgroup/cgstress/left/pids.current");
    auto right = read_file("/sys/fs/cgroup/cgstress/right/pids.current");
    if (!left || !right || *left != "0\n" || *right != "0\n") {
      return std::unexpected(85);
    }
    if (rmdir("/sys/fs/cgroup/cgstress/left") != 0 ||
        rmdir("/sys/fs/cgroup/cgstress/right") != 0) {
      return std::unexpected(86);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_freeze() {
    Shared* shared = map_shared();
    if (shared == nullptr) {
      return std::unexpected(90);
    }
    pid_t child = fork();
    if (child < 0) {
      (void)munmap(shared, 4096);
      return std::unexpected(91);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(92);
      }
      shared->ready = 1;
      while (shared->go == 0) {
      }
      while (shared->stop == 0) {
        shared->ticks = shared->ticks + 1;
      }
      _exit(0);
    }
    for (int i = 0; i < 50 && shared->ready == 0; i++) {
      usleep(10000);
    }
    if (shared->ready == 0) {
      (void)kill(child, SIGKILL);
      (void)waitpid(child, nullptr, 0);
      (void)munmap(shared, 4096);
      return std::unexpected(93);
    }
    shared->go = 1;
    usleep(30000);
    if (!write_file("/sys/fs/cgroup/cgstress/work/cgroup.freeze", "1\n")) {
      (void)kill(child, SIGKILL);
      (void)waitpid(child, nullptr, 0);
      (void)munmap(shared, 4096);
      return std::unexpected(94);
    }
    usleep(20000);
    uint32_t frozen = shared->ticks;
    usleep(50000);
    if (shared->ticks != frozen) {
      (void)write_file("/sys/fs/cgroup/cgstress/work/cgroup.freeze", "0\n");
      shared->stop = 1;
      (void)waitpid(child, nullptr, 0);
      (void)munmap(shared, 4096);
      return std::unexpected(95);
    }
    auto events = read_file("/sys/fs/cgroup/cgstress/work/cgroup.events");
    if (!events || !contains(*events, "frozen 1")) {
      (void)write_file("/sys/fs/cgroup/cgstress/work/cgroup.freeze", "0\n");
      shared->stop = 1;
      (void)waitpid(child, nullptr, 0);
      (void)munmap(shared, 4096);
      return std::unexpected(96);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/work/cgroup.freeze", "0\n")) {
      shared->stop = 1;
      (void)waitpid(child, nullptr, 0);
      (void)munmap(shared, 4096);
      return std::unexpected(97);
    }
    usleep(40000);
    if (shared->ticks <= frozen) {
      shared->stop = 1;
      (void)waitpid(child, nullptr, 0);
      (void)munmap(shared, 4096);
      return std::unexpected(98);
    }
    shared->stop = 1;
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      (void)munmap(shared, 4096);
      return std::unexpected(99);
    }
    (void)munmap(shared, 4096);
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_cpu() {
    if (!write_file("/sys/fs/cgroup/cgstress/work/cpu.max", "10000 100000\n")) {
      return std::unexpected(100);
    }
    Shared* shared = map_shared();
    if (shared == nullptr) {
      return std::unexpected(101);
    }
    pid_t child = fork();
    if (child < 0) {
      (void)munmap(shared, 4096);
      return std::unexpected(102);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(103);
      }
      shared->ready = 1;
      while (shared->stop == 0) {
        shared->ticks = shared->ticks + 1;
      }
      _exit(0);
    }
    for (int i = 0; i < 50 && shared->ready == 0; i++) {
      usleep(10000);
    }
    usleep(350000);
    shared->stop = 1;
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      (void)munmap(shared, 4096);
      return std::unexpected(104);
    }
    auto stat = read_file("/sys/fs/cgroup/cgstress/work/cpu.stat");
    (void)munmap(shared, 4096);
    if (!stat || field_u64(*stat, "nr_throttled ") == 0) {
      return std::unexpected(105);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/work/cpu.max", "max\n")) {
      return std::unexpected(106);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_memory() {
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(110);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(111);
      }
      auto cur = read_file("/sys/fs/cgroup/cgstress/work/memory.current");
      if (!cur) {
        _exit(112);
      }
      uint64_t now = parse_u64_line(*cur);
      if (now == 0) {
        _exit(113);
      }
      char lim[32];
      int n = snprintf(lim, sizeof(lim), "%llu\n",
                       static_cast<unsigned long long>(now));
      if (n <= 0 ||
          !write_file("/sys/fs/cgroup/cgstress/work/memory.max",
                      std::string_view(lim, static_cast<size_t>(n)))) {
        _exit(114);
      }
      void* p = mmap(nullptr, 1 << 20, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (p != MAP_FAILED) {
        (void)munmap(p, 1 << 20);
        _exit(115);
      }
      auto events = read_file("/sys/fs/cgroup/cgstress/work/memory.events");
      if (!events || field_u64(*events, "max ") == 0) {
        _exit(116);
      }
      if (!write_file("/sys/fs/cgroup/cgstress/work/memory.max", "max\n")) {
        _exit(117);
      }
      _exit(0);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(118);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_io() {
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(120);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(121);
      }
      UniqueFd fd(open("/bin/davecc", O_RDONLY));
      if (!fd) {
        _exit(122);
      }
      char buf[512];
      if (read(fd.get(), buf, sizeof(buf)) != static_cast<ssize_t>(sizeof(buf))) {
        _exit(123);
      }
      _exit(0);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(124);
    }
    auto stat = read_file("/sys/fs/cgroup/cgstress/work/io.stat");
    if (!stat || field_u64(*stat, "rbytes=") == 0) {
      return std::unexpected(125);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/work/io.max",
                    "8:0 riops=2 rbps=max wbps=max wiops=max\n")) {
      return std::unexpected(126);
    }
    child = fork();
    if (child < 0) {
      return std::unexpected(127);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(128);
      }
      UniqueFd fd(open("/bin/davecc", O_RDONLY));
      if (!fd) {
        _exit(129);
      }
      char buf[512];
      int64_t t0 = now_ms();
      for (int i = 0; i < 6; i++) {
        off_t off = static_cast<off_t>(i) * 256 * 1024;
        if (lseek(fd.get(), off, SEEK_SET) < 0 ||
            read(fd.get(), buf, sizeof(buf)) !=
                static_cast<ssize_t>(sizeof(buf))) {
          _exit(130);
        }
      }
      int64_t dt = now_ms() - t0;
      _exit(dt >= 1500 ? 0 : 131);
    }
    status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      (void)write_file("/sys/fs/cgroup/cgstress/work/io.max",
                       "8:0 riops=max rbps=max wbps=max wiops=max\n");
      return std::unexpected(132);
    }
    if (!write_file("/sys/fs/cgroup/cgstress/work/io.max",
                    "8:0 riops=max rbps=max wbps=max wiops=max\n")) {
      return std::unexpected(133);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_cpuset() {
    if (!write_file("/sys/fs/cgroup/cgstress/work/cpuset.cpus", "0\n")) {
      return std::unexpected(140);
    }
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(141);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(142);
      }
      cpu_set_t mask;
      CPU_ZERO(&mask);
      if (sched_getaffinity(0, sizeof(mask), &mask) != 0) {
        _exit(143);
      }
      _exit(CPU_ISSET(0, &mask) && !CPU_ISSET(1, &mask) ? 0 : 144);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(145);
    }
    auto eff = read_file("/sys/fs/cgroup/cgstress/work/cpuset.cpus.effective");
    if (!eff || !contains(*eff, "0")) {
      return std::unexpected(146);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_clone_into() {
    UniqueFd dir(open("/sys/fs/cgroup/cgstress/work", O_RDONLY | O_DIRECTORY));
    if (!dir) {
      return std::unexpected(150);
    }
    void* stack = mmap(nullptr, kChildStack, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED) {
      return std::unexpected(151);
    }
    CloneArgs args{};
    args.flags = kCloneIntoCgroup;
    args.exit_signal = SIGCHLD;
    args.stack = reinterpret_cast<uint64_t>(stack);
    args.stack_size = kChildStack;
    args.cgroup = static_cast<uint64_t>(dir.get());
    long pid = syscall(SYS_clone3, &args, sizeof(args));
    if (pid < 0) {
      (void)munmap(stack, kChildStack);
      return std::unexpected(152);
    }
    if (pid == 0) {
      auto path = read_file("/proc/self/cgroup");
      _exit(path && *path == "0::/cgstress/work\n" ? 0 : 153);
    }
    int status = 0;
    pid_t waited = waitpid(static_cast<pid_t>(pid), &status, 0);
    (void)munmap(stack, kChildStack);
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      return std::unexpected(154);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_namespace() {
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(160);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(161);
      }
      if (unshare(CLONE_NEWCGROUP) != 0) {
        _exit(162);
      }
      auto path = read_file("/proc/self/cgroup");
      _exit(path && *path == "0::/\n" ? 0 : 163);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(164);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_kill() {
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(170);
    }
    if (child == 0) {
      if (!move_self("/sys/fs/cgroup/cgstress/work")) {
        _exit(171);
      }
      for (;;) {
        pause();
      }
    }
    usleep(20000);
    if (!write_file("/sys/fs/cgroup/cgstress/work/cgroup.kill", "1\n")) {
      (void)kill(child, SIGKILL);
      (void)waitpid(child, nullptr, 0);
      return std::unexpected(172);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL) {
      return std::unexpected(173);
    }
    auto procs = read_file("/sys/fs/cgroup/cgstress/work/cgroup.procs");
    if (!procs || !procs->empty()) {
      return std::unexpected(174);
    }
    if (rmdir("/sys/fs/cgroup/cgstress/work") != 0) {
      return std::unexpected(175);
    }
    return {};
  }
};

}  // namespace

int main() { return CgroupStress{}.run(); }
