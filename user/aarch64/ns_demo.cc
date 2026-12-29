/*
 * Namespace smoke (TODO 342): unshare/setns, UTS isolation, user uid_map,
 * PID ns getpid()==1, SysV shm isolation, and the desktop sandbox path.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syscall.h>
#include <unistd.h>

#include <array>
#include <cstddef>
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
    if (int code = check_private_directory()) return fail(code);
    pid_t desktop = fork();
    if (desktop < 0) return fail(60);
    if (desktop == 0) _exit(check_desktop());
    if (int code = wait_child(desktop)) return fail(code);
    if (auto st = check_user(); !st) {
      return fail(st.error());
    }
    // Both UTS namespaces must belong to the new user namespace for setns.
    if (unshare(CLONE_NEWUTS) != 0) return fail(17);
    if (auto st = check_uts(); !st) {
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
    char uid_map[48], gid_map[48];
    snprintf(uid_map, sizeof(uid_map), "0 %u 1\n", getuid());
    snprintf(gid_map, sizeof(gid_map), "0 %u 1\n", getgid());
    if (unshare(CLONE_NEWUSER) != 0) {
      return std::unexpected(30);
    }
    if (getuid() != 65534) {
      return std::unexpected(31);
    }
    if (auto st = write_file("/proc/self/uid_map", uid_map); !st) {
      return st;
    }
    if (auto st = write_file("/proc/self/setgroups", "deny\n"); !st) {
      return st;
    }
    if (auto st = write_file("/proc/self/gid_map", gid_map); !st) {
      return st;
    }
    if (getuid() != 0 || getgid() != 0) {
      return std::unexpected(32);
    }
    return {};
  }

  static int wait_child(pid_t pid) {
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 61;
    return WEXITSTATUS(status);
  }

  static bool contains(const char* path, const char* text) {
    UniqueFd fd(open(path, O_RDONLY));
    char buf[1536];
    if (!fd) return false;
    ssize_t n = read(fd.get(), buf, sizeof(buf) - 1);
    if (n < 0) return false;
    buf[n] = '\0';
    return strstr(buf, text) != nullptr;
  }

  static int check_private_directory() {
    if (geteuid() != 0) return 0;
    char dir[64], path[80];
    // Exercise the desktop's ext4 home, not the separate /tmp ramfs.
    snprintf(dir, sizeof(dir), "/home/dallison/ns-profile-%d", getpid());
    snprintf(path, sizeof(path), "%s/data", dir);
    pid_t creator = fork();
    if (creator < 0) return 85;
    if (!creator) {
      if (setgid(1000) || setuid(1000) || mkdir(dir, 0700)) _exit(86);
      UniqueFd file(open(path, O_WRONLY | O_CREAT | O_EXCL, 0600));
      struct stat st{};
      if (!file || stat(dir, &st) || st.st_uid != 1000 || st.st_gid != 1000 ||
          (st.st_mode & 0777) != 0700 || fstat(file.get(), &st) ||
          st.st_uid != 1000 || st.st_gid != 1000) {
        if (file) {
          file.reset();
          unlink(path);
        }
        rmdir(dir);
        _exit(87);
      }
      _exit(0);
    }
    // Never clean up a pre-existing profile if mkdir or O_EXCL failed.
    if (int rc = wait_child(creator)) return rc;
    pid_t peer = fork();
    if (!peer) {
      if (setgroups(0, nullptr) || setgid(1001) || setuid(1001)) _exit(88);
      _exit(open(path, O_RDONLY) < 0 ? 0 : 89);
    }
    int rc = peer < 0 ? 90 : wait_child(peer);
    unlink(path);
    rmdir(dir);
    return rc;
  }

  static int check_desktop() {
    if (geteuid() == 0 &&
        (setgroups(0, nullptr) || setgid(1000) || setuid(1000))) return 62;
    if (getuid() != 1000 || getgid() != 1000 || geteuid() != 1000 ||
        getegid() != 1000 || !contains("/proc/self/status", "CapEff:\t0000000000000000\n") ||
        unshare(CLONE_NEWNET) != -1 || errno != EPERM)
      return 63;
    auto host_user = open_ns("user");
    auto host_net = open_ns("net");
    if (!host_user || !host_net) return 64;

    // An abstract socket is keyed by network namespace, not filesystem root.
    sockaddr_un name{};
    name.sun_family = AF_UNIX;
    int len = snprintf(name.sun_path + 1, sizeof(name.sun_path) - 1,
                       "ns-demo-%d", getpid());
    socklen_t size = offsetof(sockaddr_un, sun_path) + 1 + len;
    auto* addr = reinterpret_cast<sockaddr*>(&name);
    UniqueFd host(socket(AF_UNIX, SOCK_STREAM, 0));
    if (!host || bind(host.get(), addr, size) || listen(host.get(), 1)) return 65;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L)) return 66;

    int tid = 0;
    pid_t pid = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET |
                        CLONE_CHILD_SETTID | SIGCHLD, 0L, 0L, 0L, &tid);
    if (pid < 0) return 67;
    if (pid > 0) {
      if (int code = wait_child(pid)) return code;
      if (tid != 0 || getuid() != 1000 || getgid() != 1000 ||
          unshare(CLONE_NEWPID) != -1 || errno != EPERM) return 68;
      return 0;
    }

    if (tid != 1 || getpid() != 1 || getppid() != 0 || syscall(SYS_gettid) != 1)
      return 69;
    if (!contains("/proc/1/status", "PPid:\t0\n") ||
        !contains("/proc/1/status", "NSpid:\t1\n") ||
        !contains("/proc/1/status", "Seccomp:\t0\nSeccomp_filters:\t0\n") ||
        !contains("/proc/self/task/1/status", "NoNewPrivs:\t1\n") ||
        contains("/proc/2/status", "Name:") || syscall(SYS_kill, 2, 0) != -ESRCH)
      return 70;
    if (getuid() != 65534 || getgid() != 65534 ||
        write_file("/proc/self/uid_map", "0 0 1\n") ||
        write_file("/proc/self/uid_map", "0 1000 2\n") ||
        !write_file("/proc/self/uid_map", "0 1000 1\n") ||
        write_file("/proc/self/uid_map", "0 1000 1\n")) return 71;
    if (write_file("/proc/self/gid_map", "0 1000 1\n") ||
        write_file("/proc/self/setgroups", "denyX") ||
        !write_file("/proc/self/setgroups", "deny") ||
        write_file("/proc/self/setgroups", "allow") ||
        write_file("/proc/self/gid_map", "0 0 1\n") ||
        !write_file("/proc/self/gid_map", "0 1000 1\n") ||
        !contains("/proc/self/setgroups", "deny\n") ||
        syscall(SYS_setgroups, 0, nullptr) != -EPERM) return 72;
    uid_t r, e, s;
    gid_t gr, ge, gs;
    if (setuid(0) || setgid(0) || getresuid(&r, &e, &s) ||
        getresgid(&gr, &ge, &gs) || r || e || s || gr || ge || gs ||
        setuid(1000) == 0 || setgid(1000) == 0) return 73;
    if (!setns(host_user->get(), CLONE_NEWUSER) ||
        !setns(host_net->get(), CLONE_NEWNET) ||
        !sethostname("ns-demo", 7)) return 74;
    if (unshare(CLONE_NEWUTS) || sethostname("ns-demo", 7)) return 75;
    UniqueFd isolated(socket(AF_UNIX, SOCK_STREAM, 0));
    if (!isolated || !connect(isolated.get(), addr, size) ||
        bind(isolated.get(), addr, size)) return 76;
    UniqueFd udp(socket(AF_INET, SOCK_DGRAM, 0));
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    remote.sin_addr.s_addr = htonl(0xc0000201u);
    if (!udp || connect(udp.get(), reinterpret_cast<sockaddr*>(&remote),
                        sizeof(remote)) == 0) return 77;

    pid_t inner = fork();
    if (inner < 0) return 78;
    if (inner == 0) _exit(getpid() == 2 && getppid() == 1 ? 0 : 79);
    if (int code = wait_child(inner)) return code;
    if (inner != 2) return 80;
    UniqueFd proc(open("/proc", O_RDONLY | O_DIRECTORY));
    if (!contains("/etc/passwd", "dallison:") || chroot("/proc/self/ns") ||
        open("/etc/passwd", O_RDONLY) >= 0 ||
        open("../../etc/passwd", O_RDONLY) >= 0) return 81;
    // Chromium checks for leaked directories using its pre-opened proc fd.
    // fstatat must inspect the descriptor, not resolve readlink text in jail.
    UniqueFd fds(openat(proc.get(), "self/fd/", O_RDONLY | O_DIRECTORY));
    char fd_name[16];
    struct stat st{};
    snprintf(fd_name, sizeof(fd_name), "%d", proc.get());
    if (!proc || !fds || fstatat(fds.get(), fd_name, &st, 0) || !S_ISDIR(st.st_mode) ||
        fstatat(fds.get(), fd_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISLNK(st.st_mode))
      return 83;
    snprintf(fd_name, sizeof(fd_name), "%d", isolated.get());
    if (fstatat(fds.get(), fd_name, &st, 0) || !S_ISSOCK(st.st_mode)) return 84;
    __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
    __user_cap_data_struct empty[2]{};
    if (syscall(SYS_capset, &header, empty) || chroot("/") == 0 ||
        unshare(CLONE_NEWNET) == 0 || sethostname("dropped", 7) == 0) return 82;
    return 0;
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
    int code = wait_child(child);
    shmctl(id, IPC_RMID, nullptr);
    if (code != 0) {
      return std::unexpected(54);
    }
    return {};
  }
};

}  // namespace

int main() { return NsDemo{}.run(); }
