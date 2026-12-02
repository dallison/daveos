/*
 * /bin/timeout — run a command with a time limit.
 *
 *   timeout [OPTION]... DURATION COMMAND [ARG]...
 *
 *   -s, --signal=SIG            signal to send on timeout (default TERM)
 *   -k, --kill-after=DURATION   send KILL if COMMAND is still alive this long
 *                               after the timeout signal
 *       --foreground            don't put COMMAND in its own process group
 *   -p, --preserve-status       exit with COMMAND's status even on timeout
 *   -v, --verbose               report each signal sent
 *
 * DURATION is a number with an optional s, m, h, or d suffix. 0 disables the
 * timer. Exit status: 124 if the timeout fired, 125 if timeout itself failed,
 * 126 if COMMAND is not executable, 127 if it was not found, 137 if KILL was
 * needed, 128+N if COMMAND died from signal N, otherwise COMMAND's status.
 *
 * COMMAND runs in its own process group so the timeout signal also reaches its
 * children. SIGCHLD and forwarded signals write to a self-pipe, which wakes
 * poll() at once instead of polling on a fixed interval.
 */
#include "line_io.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr int kExitTimedOut = 124;
constexpr int kExitTimeoutFailed = 125;
constexpr int kExitNotExecutable = 126;
constexpr int kExitNotFound = 127;
constexpr int kExitKilled = 137;

constexpr long long kNsPerSec = 1000000000LL;

/* Set by the signal handler; read by the main loop. */
volatile sig_atomic_t g_forward_sig = 0;
int g_wake_fd = -1;

/* Forwarded to COMMAND. SIGCHLD only wakes the loop. */
constexpr int kForwarded[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM};

struct SigName {
  const char* name;
  int num;
};

constexpr SigName kSignals[] = {
    {"HUP", SIGHUP},   {"INT", SIGINT},   {"QUIT", SIGQUIT}, {"ILL", SIGILL},
    {"TRAP", SIGTRAP}, {"ABRT", SIGABRT}, {"BUS", SIGBUS},   {"FPE", SIGFPE},
    {"KILL", SIGKILL}, {"USR1", SIGUSR1}, {"SEGV", SIGSEGV}, {"USR2", SIGUSR2},
    {"PIPE", SIGPIPE}, {"ALRM", SIGALRM}, {"TERM", SIGTERM}, {"CHLD", SIGCHLD},
    {"CONT", SIGCONT}, {"STOP", SIGSTOP}, {"TSTP", SIGTSTP}, {"TTIN", SIGTTIN},
    {"TTOU", SIGTTOU},
};

const char* signal_name(int sig) {
  for (const auto& s : kSignals) {
    if (s.num == sig) {
      return s.name;
    }
  }
  return nullptr;
}

void on_signal(int sig) {
  int saved = errno;
  if (sig != SIGCHLD) {
    g_forward_sig = sig;
  }
  if (g_wake_fd >= 0) {
    char b = 0;
    (void)::write(g_wake_fd, &b, 1);
  }
  errno = saved;
}

long long now_ns() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * kNsPerSec + ts.tv_nsec;
}

/* Parse SIG, SIGSIG or a number (1-64). Case-insensitive. */
std::optional<int> parse_signal(std::string_view s) {
  if (auto v = binutil::parse_ll(s)) {
    if (*v <= 0 || *v > 64) {
      return std::nullopt;
    }
    return static_cast<int>(*v);
  }
  std::string up;
  for (char c : s) {
    up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  }
  if (up.starts_with("SIG")) {
    up.erase(0, 3);
  }
  for (const auto& sn : kSignals) {
    if (up == sn.name) {
      return sn.num;
    }
  }
  return std::nullopt;
}

/* Returns nanoseconds; 0 means no timer. Fails on negative or junk input. */
std::optional<long long> parse_duration_ns(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  double scale = 1.0;
  switch (s.back()) {
    case 's':
      s.remove_suffix(1);
      break;
    case 'm':
      scale = 60.0;
      s.remove_suffix(1);
      break;
    case 'h':
      scale = 3600.0;
      s.remove_suffix(1);
      break;
    case 'd':
      scale = 86400.0;
      s.remove_suffix(1);
      break;
    default:
      break;
  }
  double v = 0;
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size() || !(v >= 0)) {
    return std::nullopt;
  }
  double ns = v * scale * 1e9;
  if (ns > 9.0e18) {
    ns = 9.0e18;
  }
  return static_cast<long long>(ns + 0.5);
}

struct Options {
  int signal = SIGTERM;
  long long timeout_ns = 0;
  long long kill_after_ns = 0;
  bool foreground = false;
  bool preserve = false;
  bool verbose = false;
  std::vector<char*> cmd;  /* argv for execvp, NULL-terminated. */
};

void usage(FILE* out) {
  std::println(out, "usage: timeout [OPTION]... DURATION COMMAND [ARG]...");
  std::println(out, "  -s, --signal=SIG           signal to send (default TERM)");
  std::println(out, "  -k, --kill-after=DURATION  send KILL after this long more");
  std::println(out, "      --foreground           do not run COMMAND in its own group");
  std::println(out, "  -p, --preserve-status      exit with COMMAND's status on timeout");
  std::println(out, "  -v, --verbose              report each signal sent");
}

/* Returns nullopt after printing a diagnostic. -h exits directly. */
std::optional<Options> parse(int argc, char** argv) {
  Options o;
  std::optional<std::string> kill_after_text;
  int i = 1;
  for (; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "--") {
      i++;
      break;
    }
    if (a.size() < 2 || a[0] != '-') {
      break;
    }
    if (a == "-h" || a == "--help") {
      usage(stdout);
      std::exit(0);
    }
    if (a == "--foreground") {
      o.foreground = true;
      continue;
    }
    if (a == "--preserve-status") {
      o.preserve = true;
      continue;
    }
    if (a == "--verbose") {
      o.verbose = true;
      continue;
    }
    if (a.starts_with("--")) {
      auto eq = a.find('=');
      std::string_view name = a.substr(0, eq);
      std::optional<std::string_view> value;
      if (eq != std::string_view::npos) {
        value = a.substr(eq + 1);
      }
      if (name != "--signal" && name != "--kill-after") {
        std::println(stderr, "timeout: unrecognized option '{}'", a);
        usage(stderr);
        return std::nullopt;
      }
      if (!value) {
        if (i + 1 >= argc) {
          std::println(stderr, "timeout: option '{}' requires an argument", name);
          return std::nullopt;
        }
        value = argv[++i];
      }
      if (name == "--signal") {
        auto sig = parse_signal(*value);
        if (!sig) {
          std::println(stderr, "timeout: invalid signal '{}'", *value);
          return std::nullopt;
        }
        o.signal = *sig;
      } else {
        kill_after_text = std::string(*value);
      }
      continue;
    }
    /* Short options: flags cluster; -s and -k take a value. */
    for (size_t j = 1; j < a.size(); j++) {
      char c = a[j];
      if (c == 'p') {
        o.preserve = true;
      } else if (c == 'v') {
        o.verbose = true;
      } else if (c == 's' || c == 'k') {
        std::string_view value;
        if (j + 1 < a.size()) {
          value = a.substr(j + 1);
        } else {
          if (i + 1 >= argc) {
            std::println(stderr, "timeout: option requires an argument -- '{}'", c);
            return std::nullopt;
          }
          value = argv[++i];
        }
        if (c == 's') {
          auto sig = parse_signal(value);
          if (!sig) {
            std::println(stderr, "timeout: invalid signal '{}'", value);
            return std::nullopt;
          }
          o.signal = *sig;
        } else {
          kill_after_text = std::string(value);
        }
        break;
      } else {
        std::println(stderr, "timeout: invalid option -- '{}'", c);
        usage(stderr);
        return std::nullopt;
      }
    }
  }
  if (kill_after_text) {
    auto ns = parse_duration_ns(*kill_after_text);
    if (!ns) {
      std::println(stderr, "timeout: invalid time interval '{}'", *kill_after_text);
      return std::nullopt;
    }
    o.kill_after_ns = *ns;
  }
  if (i >= argc) {
    usage(stderr);
    return std::nullopt;
  }
  auto dur = parse_duration_ns(argv[i++]);
  if (!dur) {
    std::println(stderr, "timeout: invalid time interval '{}'", argv[i - 1]);
    return std::nullopt;
  }
  o.timeout_ns = *dur;
  for (; i < argc; i++) {
    o.cmd.push_back(argv[i]);
  }
  if (o.cmd.empty()) {
    usage(stderr);
    return std::nullopt;
  }
  o.cmd.push_back(nullptr);
  return o;
}

/* Signal COMMAND's process group, or just COMMAND under --foreground. */
void signal_command(pid_t pid, int sig, bool group) {
  if (group && kill(-pid, sig) == 0) {
    return;
  }
  (void)kill(pid, sig);
}

void install_handler(int sig, void (*handler)(int)) {
  struct sigaction sa{};
  sa.sa_handler = handler;
  sigemptyset(&sa.sa_mask);
  sigaction(sig, &sa, nullptr);
}

int run(const Options& o) {
  int fds[2];
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
    std::println(stderr, "timeout: cannot create pipe: {}", std::strerror(errno));
    return kExitTimeoutFailed;
  }
  g_wake_fd = fds[1];
  install_handler(SIGCHLD, on_signal);
  for (int sig : kForwarded) {
    install_handler(sig, on_signal);
  }

  pid_t pid = fork();
  if (pid < 0) {
    std::println(stderr, "timeout: fork failed: {}", std::strerror(errno));
    return kExitTimeoutFailed;
  }
  if (pid == 0) {
    /* Child: default dispositions, own group unless --foreground, then exec. */
    install_handler(SIGCHLD, SIG_DFL);
    for (int sig : kForwarded) {
      install_handler(sig, SIG_DFL);
    }
    if (!o.foreground) {
      (void)setpgid(0, 0);
    }
    execvp(o.cmd[0], o.cmd.data());
    int err = errno;
    std::println(stderr, "timeout: failed to run command '{}': {}", o.cmd[0],
                 std::strerror(err));
    _exit(err == ENOENT ? kExitNotFound : kExitNotExecutable);
  }
  /* Also set from the parent so the group exists before any signal is sent. */
  if (!o.foreground) {
    (void)setpgid(pid, pid);
  }

  const long long start = now_ns();
  const long long deadline = o.timeout_ns > 0 ? start + o.timeout_ns : -1;
  long long kill_deadline = -1;
  bool timed_out = false;
  bool killed = false;
  int status = 0;
  const bool group = !o.foreground;
  const char* cmd_name = o.cmd[0];

  for (;;) {
    /* Drain wakeups first, so any signal after this point wakes poll(). */
    char drain[64];
    while (::read(fds[0], drain, sizeof(drain)) > 0) {
    }

    int st = 0;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid) {
      status = st;
      break;
    }
    if (r < 0 && errno != EINTR) {
      std::println(stderr, "timeout: waitpid failed: {}", std::strerror(errno));
      status = 0;
      break;
    }

    if (g_forward_sig != 0) {
      int sig = g_forward_sig;
      g_forward_sig = 0;
      signal_command(pid, sig, group);
    }

    long long now = now_ns();
    if (!timed_out && deadline >= 0 && now >= deadline) {
      timed_out = true;
      if (o.verbose) {
        const char* sn = signal_name(o.signal);
        if (sn != nullptr) {
          std::println(stderr, "timeout: sending signal {} to command '{}'", sn,
                       cmd_name);
        } else {
          std::println(stderr, "timeout: sending signal {} to command '{}'",
                       o.signal, cmd_name);
        }
      }
      signal_command(pid, o.signal, group);
      /* A stopped COMMAND would never see the signal without CONT. */
      signal_command(pid, SIGCONT, group);
      if (o.kill_after_ns > 0) {
        kill_deadline = now + o.kill_after_ns;
      }
      continue;
    }
    if (timed_out && kill_deadline >= 0 && now >= kill_deadline) {
      if (o.verbose) {
        std::println(stderr, "timeout: sending signal KILL to command '{}'", cmd_name);
      }
      signal_command(pid, SIGKILL, group);
      killed = true;
      kill_deadline = -1;
      continue;
    }

    /* Sleep until the next deadline, or until a signal writes to the pipe. */
    long long next = -1;
    if (!timed_out && deadline >= 0) {
      next = deadline;
    }
    if (timed_out && kill_deadline >= 0) {
      next = kill_deadline;
    }
    int wait_ms = -1;
    if (next >= 0) {
      long long left = next - now;
      wait_ms = left <= 0 ? 0 : static_cast<int>((left + 999999) / 1000000);
    }
    struct pollfd pfd = {fds[0], POLLIN, 0};
    (void)::poll(&pfd, 1, wait_ms);
  }

  close(fds[0]);
  close(fds[1]);
  g_wake_fd = -1;

  if (timed_out && !o.preserve) {
    return killed ? kExitKilled : kExitTimedOut;
  }
  /* DaveOS reports the shell-style value (exit code, or 128+N for signal N),
   * not the Linux wait layout that WIFEXITED/WEXITSTATUS decode. */
  return status & 0xff;
}

}  // namespace

int main(int argc, char** argv) {
  auto opt = parse(argc, argv);
  if (!opt) {
    return kExitTimeoutFailed;
  }
  return run(*opt);
}
