/*
 * /bin/time — time a simple command.
 *
 *   time [-p] command [args...]
 *
 * Also reports /proc/kprof deltas (virtio-blk wait, syscall time, faults)
 * so wall-clock slowness can be attributed without guessing.
 */
#include <fcntl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct KProfSnap {
  uint64_t blk_wait_ns = 0;
  uint64_t blk_reqs = 0;
  uint64_t blk_bytes = 0;
  uint64_t syscall_ns = 0;
  uint64_t syscall_count = 0;
  uint64_t fault_ns = 0;
  uint64_t fault_count = 0;
};

bool parse_kprof_line(std::string_view line, KProfSnap* out) {
  auto space = line.find(' ');
  if (space == std::string_view::npos || space == 0) {
    return false;
  }
  std::string_view key = line.substr(0, space);
  std::string_view val = line.substr(space + 1);
  char num[32];
  if (val.size() >= sizeof(num)) {
    return false;
  }
  std::memcpy(num, val.data(), val.size());
  num[val.size()] = '\0';
  char* end = nullptr;
  unsigned long long n = std::strtoull(num, &end, 10);
  if (end == num) {
    return false;
  }
  if (key == "blk_wait_ns") {
    out->blk_wait_ns = n;
  } else if (key == "blk_reqs") {
    out->blk_reqs = n;
  } else if (key == "blk_bytes") {
    out->blk_bytes = n;
  } else if (key == "syscall_ns") {
    out->syscall_ns = n;
  } else if (key == "syscall_count") {
    out->syscall_count = n;
  } else if (key == "fault_ns") {
    out->fault_ns = n;
  } else if (key == "fault_count") {
    out->fault_count = n;
  } else {
    return false;
  }
  return true;
}

std::optional<KProfSnap> read_kprof() {
  int fd = open("/proc/kprof", O_RDONLY);
  if (fd < 0) {
    return std::nullopt;
  }
  char buf[4096];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n < 0) {
    return std::nullopt;
  }
  buf[n] = '\0';
  KProfSnap snap{};
  size_t i = 0;
  while (i < static_cast<size_t>(n)) {
    size_t start = i;
    while (i < static_cast<size_t>(n) && buf[i] != '\n') {
      i++;
    }
    std::string_view line(buf + start, i - start);
    if (!line.empty() && line[0] != '#') {
      (void)parse_kprof_line(line, &snap);
    }
    if (i < static_cast<size_t>(n) && buf[i] == '\n') {
      i++;
    }
  }
  return snap;
}

void reset_kprof() {
  int fd = open("/proc/kprof", O_WRONLY);
  if (fd < 0) {
    return;
  }
  const char* cmd = "reset\n";
  (void)write(fd, cmd, 6);
  close(fd);
}

class Time {
 public:
  struct Options {
    bool posix = false;
    std::vector<std::string> cmd;
  };

  static void usage() {
    std::println(stderr, "usage: time [-p] command [args...]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    int i = 1;
    for (; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-p") {
        o.posix = true;
        continue;
      }
      break;
    }
    for (; i < argc; i++) {
      o.cmd.emplace_back(argv[i]);
    }
    if (o.cmd.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  static double timespec_diff(const timespec& a, const timespec& b) {
    return (static_cast<double>(b.tv_sec) - static_cast<double>(a.tv_sec)) +
           (static_cast<double>(b.tv_nsec) - static_cast<double>(a.tv_nsec)) /
               1e9;
  }

  static double ns_to_s(uint64_t ns) {
    return static_cast<double>(ns) / 1e9;
  }

  int run(const Options& opt) const {
    std::vector<char*> argv;
    for (auto& s : const_cast<std::vector<std::string>&>(opt.cmd)) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    reset_kprof();
    auto before = read_kprof();

    timespec t0{};
    timespec t1{};
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t pid = fork();
    if (pid < 0) {
      std::println(stderr, "time: fork failed");
      return 1;
    }
    if (pid == 0) {
      execvp(argv[0], argv.data());
      std::println(stderr, "time: {}: exec failed", argv[0]);
      _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
      return 1;
    }
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);
    auto after = read_kprof();
    double elapsed = timespec_diff(t0, t1);

    double sys_s = 0.0;
    double blk_s = 0.0;
    double fault_s = 0.0;
    uint64_t blk_reqs = 0;
    uint64_t blk_bytes = 0;
    uint64_t syscalls = 0;
    uint64_t faults = 0;
    if (before && after) {
      sys_s = ns_to_s(after->syscall_ns - before->syscall_ns);
      blk_s = ns_to_s(after->blk_wait_ns - before->blk_wait_ns);
      fault_s = ns_to_s(after->fault_ns - before->fault_ns);
      blk_reqs = after->blk_reqs - before->blk_reqs;
      blk_bytes = after->blk_bytes - before->blk_bytes;
      syscalls = after->syscall_count - before->syscall_count;
      faults = after->fault_count - before->fault_count;
    }
    /* Approximate EL0 time as wall minus measured kernel-side buckets. */
    double user_s = elapsed - sys_s;
    if (user_s < 0.0) {
      user_s = 0.0;
    }

    if (opt.posix) {
      std::println(stderr, "real {:.3f}", elapsed);
      std::println(stderr, "user {:.3f}", user_s);
      std::println(stderr, "sys {:.3f}", sys_s);
    } else {
      std::println(stderr, "");
      std::println(stderr, "real\t{:.3f}s", elapsed);
      std::println(stderr, "user\t{:.3f}s\t(approx wall - syscall)", user_s);
      std::println(stderr, "sys\t{:.3f}s\t({} syscalls)", sys_s, syscalls);
      std::println(stderr, "blk\t{:.3f}s\t({} reqs, {} bytes)", blk_s, blk_reqs,
                   blk_bytes);
      std::println(stderr, "fault\t{:.3f}s\t({} faults)", fault_s, faults);
      /* Echo per-NR histogram lines from the after snapshot text. */
      if (after) {
        int kfd = open("/proc/kprof", O_RDONLY);
        if (kfd >= 0) {
          char kbuf[4096];
          ssize_t kn = read(kfd, kbuf, sizeof(kbuf) - 1);
          close(kfd);
          if (kn > 0) {
            kbuf[kn] = '\0';
            size_t i = 0;
            size_t total = static_cast<size_t>(kn);
            while (i < total) {
              size_t start = i;
              while (i < total && kbuf[i] != '\n') {
                i++;
              }
              std::string_view line(kbuf + start, i - start);
              if (line.size() > 4 && line.substr(0, 4) == "sys_") {
                std::println(stderr, "{}", line);
              }
              if (i < total && kbuf[i] == '\n') {
                i++;
              }
            }
          }
        }
      }
    }
    if (WIFEXITED(st)) {
      return WEXITSTATUS(st);
    }
    return 1;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Time::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Time{}.run(*opt);
}
