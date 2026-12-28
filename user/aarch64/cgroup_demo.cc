/*
 * Cgroup v2 smoke (TODO 336): core files, controllers, /proc/PID/cgroup,
 * moving a process, clone3 CLONE_INTO_CGROUP, and a cgroup namespace view.
 */
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace {

constexpr uint64_t kCloneIntoCgroup = 0x200000000ULL;
constexpr size_t kChildStack = 64 * 1024;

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

class CgroupDemo {
 public:
  [[nodiscard]] int run() {
    if (auto st = check_root(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_child_files(); !st) {
      cleanup();
      return fail(st.error());
    }
    if (auto st = check_move(); !st) {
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
    cleanup();
    printf("cgroup_demo ok\n");
    return 0;
  }

 private:
  static int fail(int code) {
    printf("cgroup_demo FAIL %d\n", code);
    return code;
  }

  static void cleanup() {
    (void)rmdir("/sys/fs/cgroup/cgdemo");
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
    std::array<char, 512> buf{};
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

  [[nodiscard]] std::expected<void, int> check_root() {
    auto path = read_file("/proc/self/cgroup");
    if (!path || *path != "0::/\n") {
      return std::unexpected(30);
    }
    auto ctl = read_file("/sys/fs/cgroup/cgroup.controllers");
    if (!ctl || !contains(*ctl, "cpu") || !contains(*ctl, "cpuset") ||
        !contains(*ctl, "io") || !contains(*ctl, "memory") ||
        !contains(*ctl, "pids")) {
      return std::unexpected(31);
    }
    auto type = read_file("/sys/fs/cgroup/cgroup.type");
    if (!type || *type != "domain\n") {
      return std::unexpected(32);
    }
    if (mkdir("/sys/fs/cgroup/cgdemo", 0755) != 0) {
      return std::unexpected(33);
    }
    if (!write_file("/sys/fs/cgroup/cgroup.subtree_control",
                    "+cpu +cpuset +io +memory +pids\n")) {
      return std::unexpected(34);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_child_files() {
    auto max = read_file("/sys/fs/cgroup/cgdemo/pids.max");
    if (!max || *max != "max\n") {
      return std::unexpected(40);
    }
    if (!write_file("/sys/fs/cgroup/cgdemo/cpu.weight", "200\n")) {
      return std::unexpected(41);
    }
    auto weight = read_file("/sys/fs/cgroup/cgdemo/cpu.weight");
    if (!weight || *weight != "200\n") {
      return std::unexpected(42);
    }
    if (!write_file("/sys/fs/cgroup/cgdemo/memory.max", "max\n")) {
      return std::unexpected(43);
    }
    auto mem = read_file("/sys/fs/cgroup/cgdemo/memory.current");
    if (!mem || mem->empty()) {
      return std::unexpected(44);
    }
    if (!write_file("/sys/fs/cgroup/cgdemo/cpuset.cpus", "0\n")) {
      return std::unexpected(45);
    }
    auto cpus = read_file("/sys/fs/cgroup/cgdemo/cpuset.cpus.effective");
    if (!cpus || !contains(*cpus, "0")) {
      return std::unexpected(46);
    }
    if (!write_file("/sys/fs/cgroup/cgdemo/io.max",
                    "8:0 rbps=max wbps=max riops=max wiops=max\n")) {
      return std::unexpected(47);
    }
    auto io = read_file("/sys/fs/cgroup/cgdemo/io.stat");
    if (!io || !contains(*io, "rbytes=")) {
      return std::unexpected(48);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_move() {
    int pipefd[2]{};
    if (pipe(pipefd) != 0) {
      return std::unexpected(50);
    }
    UniqueFd rd(pipefd[0]);
    UniqueFd wr(pipefd[1]);
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(51);
    }
    if (child == 0) {
      wr.reset();
      char pidbuf[16];
      int n = snprintf(pidbuf, sizeof(pidbuf), "%d\n", getpid());
      if (n <= 0 ||
          !write_file("/sys/fs/cgroup/cgdemo/cgroup.procs",
                      std::string_view(pidbuf, static_cast<size_t>(n)))) {
        _exit(52);
      }
      char go = 0;
      if (read(rd.get(), &go, 1) != 1) {
        _exit(53);
      }
      _exit(0);
    }
    rd.reset();
    std::array<char, 64> procpath{};
    snprintf(procpath.data(), procpath.size(), "/proc/%d/cgroup", child);
    bool moved = false;
    for (int i = 0; i < 50; i++) {
      auto path = read_file(procpath.data());
      if (path && *path == "0::/cgdemo\n") {
        moved = true;
        break;
      }
      usleep(10000);
    }
    char go = 1;
    (void)write(wr.get(), &go, 1);
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(54);
    }
    if (!moved) {
      return std::unexpected(55);
    }
    auto procs = read_file("/sys/fs/cgroup/cgdemo/cgroup.procs");
    if (!procs) {
      return std::unexpected(56);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_clone_into() {
    UniqueFd dir(open("/sys/fs/cgroup/cgdemo", O_RDONLY | O_DIRECTORY));
    if (!dir) {
      return std::unexpected(60);
    }
    void* stack = mmap(nullptr, kChildStack, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED) {
      return std::unexpected(61);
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
      return std::unexpected(62);
    }
    if (pid == 0) {
      auto path = read_file("/proc/self/cgroup");
      _exit(path && *path == "0::/cgdemo\n" ? 0 : 63);
    }
    int status = 0;
    pid_t waited = waitpid(static_cast<pid_t>(pid), &status, 0);
    (void)munmap(stack, kChildStack);
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      return std::unexpected(64);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_namespace() {
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(70);
    }
    if (child == 0) {
      char pidbuf[16];
      int n = snprintf(pidbuf, sizeof(pidbuf), "%d\n", getpid());
      if (n <= 0 ||
          !write_file("/sys/fs/cgroup/cgdemo/cgroup.procs",
                      std::string_view(pidbuf, static_cast<size_t>(n)))) {
        _exit(71);
      }
      if (unshare(CLONE_NEWCGROUP) != 0) {
        _exit(72);
      }
      auto path = read_file("/proc/self/cgroup");
      _exit(path && *path == "0::/\n" ? 0 : 73);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(74);
    }
    return {};
  }
};

}  // namespace

int main() { return CgroupDemo{}.run(); }
