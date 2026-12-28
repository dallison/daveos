/*
 * Namespace smoke (TODO 342): unshare/setns, UTS isolation, user uid_map,
 * PID ns getpid()==1, SysV shm isolation, and /proc/self/ns magic links.
 */
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {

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

class NsDemo {
 public:
  [[nodiscard]] int run() {
    if (auto st = check_uts(); !st) {
      return fail(st.error());
    }
    if (auto st = check_user(); !st) {
      return fail(st.error());
    }
    if (auto st = check_pid(); !st) {
      return fail(st.error());
    }
    if (auto st = check_ipc(); !st) {
      return fail(st.error());
    }
    printf("ns_demo ok\n");
    return 0;
  }

 private:
  static int fail(int code) {
    printf("ns_demo FAIL %d\n", code);
    return code;
  }

  [[nodiscard]] static std::expected<UniqueFd, int> open_ns(
      std::string_view type) {
    std::string path = "/proc/self/ns/";
    path.append(type);
    UniqueFd fd(open(path.c_str(), O_RDONLY));
    if (!fd) {
      return std::unexpected(10);
    }
    return fd;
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

  [[nodiscard]] std::expected<void, int> check_uts() {
    auto held = open_ns("uts");
    if (!held) {
      return std::unexpected(held.error());
    }
    std::array<char, 65> before{};
    if (gethostname(before.data(), before.size()) != 0) {
      return std::unexpected(11);
    }
    if (unshare(CLONE_NEWUTS) != 0) {
      return std::unexpected(12);
    }
    if (sethostname("ns-demo", 7) != 0) {
      return std::unexpected(13);
    }
    std::array<char, 65> now{};
    if (gethostname(now.data(), now.size()) != 0 ||
        std::string_view(now.data()) != "ns-demo") {
      return std::unexpected(14);
    }
    if (setns(held->get(), CLONE_NEWUTS) != 0) {
      return std::unexpected(15);
    }
    std::array<char, 65> after{};
    if (gethostname(after.data(), after.size()) != 0 ||
        std::string_view(after.data()) != std::string_view(before.data())) {
      return std::unexpected(16);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_user() {
    if (unshare(CLONE_NEWUSER) != 0) {
      return std::unexpected(30);
    }
    if (getuid() != 65534) {
      return std::unexpected(31);
    }
    if (auto st = write_file("/proc/self/uid_map", "0 0 1\n"); !st) {
      return st;
    }
    if (auto st = write_file("/proc/self/gid_map", "0 0 1\n"); !st) {
      return st;
    }
    if (getuid() != 0 || getgid() != 0) {
      return std::unexpected(32);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_pid() {
    pid_t child = fork();
    if (child < 0) {
      return std::unexpected(40);
    }
    if (child == 0) {
      if (unshare(CLONE_NEWPID) != 0) {
        _exit(41);
      }
      pid_t inner = fork();
      if (inner < 0) {
        _exit(42);
      }
      if (inner == 0) {
        _exit(getpid() == 1 ? 0 : 43);
      }
      int status = 0;
      if (waitpid(inner, &status, 0) != inner || !WIFEXITED(status) ||
          WEXITSTATUS(status) != 0) {
        _exit(44);
      }
      _exit(0);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(45);
    }
    return {};
  }

  [[nodiscard]] std::expected<void, int> check_ipc() {
    constexpr key_t kKey = 0x4e533031;
    int id = shmget(kKey, 4096, IPC_CREAT | 0666);
    if (id < 0) {
      return std::unexpected(50);
    }
    pid_t child = fork();
    if (child < 0) {
      shmctl(id, IPC_RMID, nullptr);
      return std::unexpected(51);
    }
    if (child == 0) {
      if (unshare(CLONE_NEWIPC) != 0) {
        _exit(52);
      }
      int hidden = shmget(kKey, 4096, 0666);
      _exit(hidden < 0 ? 0 : 53);
    }
    int status = 0;
    shmctl(id, IPC_RMID, nullptr);
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      return std::unexpected(54);
    }
    return {};
  }
};

}  // namespace

int main() { return NsDemo{}.run(); }
