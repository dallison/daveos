/*
 * /bin/top — show processes and system load, refreshed periodically.
 *
 *   top [-b] [-n COUNT] [-d SECS]
 *
 * Interactive by default: redraws every SECS (default 3), a key refreshes
 * at once, and q quits. -b prints frames without clearing the screen, which
 * suits logs and pipes. -n stops after COUNT frames.
 *
 * Data comes from /proc: /proc/stat for CPU ticks, /proc/meminfo,
 * /proc/uptime, /proc/loadavg, and /proc/PID/{stat,status} per process.
 * CPU% for a process is its change in utime+stime divided by the change
 * in total CPU ticks over the same interval (100 Hz, one CPU).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

/* Scheduler tick rate used for TIME+ and the CPU counters in /proc/stat. */
constexpr uint64_t kTicksPerSec = 100;

/* Lines above the process table: uptime, tasks, cpu, mem, blank, header. */
constexpr int kHeaderLines = 6;

struct CpuTotals {
  uint64_t user = 0;
  uint64_t nice = 0;
  uint64_t system = 0;
  uint64_t idle = 0;
  uint64_t iowait = 0;
  uint64_t irq = 0;
  uint64_t softirq = 0;
  uint64_t steal = 0;

  uint64_t sum() const {
    return user + nice + system + idle + iowait + irq + softirq + steal;
  }
};

struct MemInfo {
  uint64_t total_kb = 0;
  uint64_t free_kb = 0;
  uint64_t avail_kb = 0;
};

struct Proc {
  uint32_t pid = 0;
  uint32_t ppid = 0;
  uint32_t uid = 0;
  char state = '?';
  uint32_t priority = 0;
  int64_t nice = 0;
  uint32_t threads = 1;
  uint64_t ticks = 0; /* utime + stime, in scheduler ticks */
  std::string name;
  double cpu_pct = 0.0;
};

struct Snapshot {
  CpuTotals cpu;
  std::vector<Proc> procs;
};

struct Options {
  bool batch = false;
  long count = -1; /* -1: run until quit */
  double delay_secs = 3.0;
};

void usage() {
  std::println(stderr, "usage: top [-b] [-n COUNT] [-d SECS]");
  std::println(stderr, "  -b       batch mode (no screen clearing)");
  std::println(stderr, "  -n COUNT stop after COUNT frames");
  std::println(stderr, "  -d SECS  seconds between frames (default 3)");
  std::println(stderr, "  in interactive mode: q quits, any other key refreshes");
}

std::string read_file(const char* path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    return {};
  }
  std::string out;
  char buf[512];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    out.append(buf, static_cast<size_t>(n));
  }
  close(fd);
  return out;
}

/* Tokens of |s| split on spaces/tabs; empty tokens are skipped. */
std::vector<std::string_view> split_ws(std::string_view s) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) {
      i++;
    }
    size_t j = i;
    while (j < s.size() && s[j] != ' ' && s[j] != '\t' && s[j] != '\n') {
      j++;
    }
    if (j > i) {
      out.push_back(s.substr(i, j - i));
    }
    i = j;
  }
  return out;
}

template <typename T>
bool parse_int(std::string_view s, T* out) {
  T v{};
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return false;
  }
  *out = v;
  return true;
}

bool read_cpu(CpuTotals* out) {
  std::string text = read_file("/proc/stat");
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string_view l(text.data() + i, eol - i);
    /* The aggregate line is "cpu " followed by spaces; "cpu0" is per-CPU. */
    if (l.starts_with("cpu ") || l.starts_with("cpu\t")) {
      auto f = split_ws(l.substr(3));
      uint64_t v[8] = {};
      for (size_t k = 0; k < 8 && k < f.size(); k++) {
        (void)parse_int(f[k], &v[k]);
      }
      out->user = v[0];
      out->nice = v[1];
      out->system = v[2];
      out->idle = v[3];
      out->iowait = v[4];
      out->irq = v[5];
      out->softirq = v[6];
      out->steal = v[7];
      return true;
    }
    i = eol + 1;
  }
  return false;
}

MemInfo read_meminfo() {
  MemInfo mi;
  std::string text = read_file("/proc/meminfo");
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string_view l(text.data() + i, eol - i);
    auto colon = l.find(':');
    if (colon != std::string_view::npos) {
      auto f = split_ws(l.substr(colon + 1));
      uint64_t kb = 0;
      if (!f.empty() && parse_int(f[0], &kb)) {
        std::string_view key = l.substr(0, colon);
        if (key == "MemTotal") {
          mi.total_kb = kb;
        } else if (key == "MemFree") {
          mi.free_kb = kb;
        } else if (key == "MemAvailable") {
          mi.avail_kb = kb;
        }
      }
    }
    i = eol + 1;
  }
  return mi;
}

/* Parse /proc/PID/stat. The command name is in parentheses and may contain
 * spaces, so the fields after the last ')' are counted from the state. */
bool load_stat(uint32_t pid, Proc* p) {
  std::string text = read_file(std::format("/proc/{}/stat", pid).c_str());
  size_t open = text.find('(');
  size_t close = text.rfind(')');
  if (open == std::string::npos || close == std::string::npos ||
      close < open) {
    return false;
  }
  p->name = text.substr(open + 1, close - open - 1);
  auto f = split_ws(std::string_view(text).substr(close + 1));
  /* f[0]=state f[1]=ppid f[11]=utime f[12]=stime f[15]=priority
   * f[16]=nice f[17]=num_threads */
  if (f.size() < 18) {
    return false;
  }
  p->state = f[0].empty() ? '?' : f[0][0];
  uint64_t ppid = 0;
  (void)parse_int(f[1], &ppid);
  p->ppid = static_cast<uint32_t>(ppid);
  uint64_t ut = 0;
  uint64_t st = 0;
  (void)parse_int(f[11], &ut);
  (void)parse_int(f[12], &st);
  p->ticks = ut + st;
  (void)parse_int(f[15], &p->priority);
  (void)parse_int(f[16], &p->nice);
  (void)parse_int(f[17], &p->threads);
  return true;
}

/* Real UID from the "Uid:" line of /proc/PID/status. */
bool load_uid(uint32_t pid, uint32_t* uid) {
  std::string text = read_file(std::format("/proc/{}/status", pid).c_str());
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string_view l(text.data() + i, eol - i);
    if (l.starts_with("Uid:")) {
      auto f = split_ws(l.substr(4));
      return !f.empty() && parse_int(f[0], uid);
    }
    i = eol + 1;
  }
  return false;
}

std::vector<uint32_t> list_pids() {
  std::vector<uint32_t> pids;
  DIR* dir = opendir("/proc");
  if (dir == nullptr) {
    return pids;
  }
  while (struct dirent* dent = readdir(dir)) {
    uint32_t pid = 0;
    if (parse_int(dent->d_name, &pid)) {
      pids.push_back(pid);
    }
  }
  closedir(dir);
  std::sort(pids.begin(), pids.end());
  return pids;
}

Snapshot take_snapshot() {
  Snapshot snap;
  (void)read_cpu(&snap.cpu);
  for (uint32_t pid : list_pids()) {
    Proc p;
    p.pid = pid;
    if (!load_stat(pid, &p)) {
      continue; /* exited between readdir and read */
    }
    if (!load_uid(pid, &p.uid)) {
      p.uid = 0;
    }
    snap.procs.push_back(std::move(p));
  }
  return snap;
}

std::string uid_name(uint32_t id) {
  if (struct passwd* pw = getpwuid(static_cast<uid_t>(id));
      pw != nullptr && pw->pw_name != nullptr && pw->pw_name[0] != '\0') {
    return pw->pw_name;
  }
  return std::format("{}", id);
}

/* Linux-style m:ss.cc. Ticks are centiseconds, since the scheduler runs at
 * kTicksPerSec (100 Hz). */
std::string format_cpu_time(uint64_t ticks) {
  uint64_t mins = ticks / (60 * kTicksPerSec);
  uint64_t secs = (ticks / kTicksPerSec) % 60;
  uint64_t cs = ticks % kTicksPerSec;
  return std::format("{}:{:02}.{:02}", mins, secs, cs);
}

std::string format_uptime_words(double secs) {
  auto total = static_cast<unsigned long long>(secs);
  unsigned long long days = total / 86400;
  total %= 86400;
  unsigned long long hours = total / 3600;
  total %= 3600;
  unsigned long long mins = total / 60;
  if (days > 0) {
    return std::format("{} day{}, {:02}:{:02}", days, days == 1 ? "" : "s",
                       hours, mins);
  }
  if (hours > 0) {
    return std::format("{:02}:{:02}", hours, mins);
  }
  return std::format("{} min", mins);
}

/* Render one frame. |prev| is the earlier snapshot; the CPU% values come
 * from the tick deltas between |prev| and |cur|. */
std::string render(const Snapshot& prev, Snapshot& cur, int rows,
                   bool limit_rows) {
  std::unordered_map<uint32_t, uint64_t> prev_ticks;
  prev_ticks.reserve(prev.procs.size());
  for (const Proc& p : prev.procs) {
    prev_ticks.emplace(p.pid, p.ticks);
  }

  /* Total CPU ticks elapsed; the per-process share is relative to this. */
  uint64_t dtot = cur.cpu.sum() > prev.cpu.sum()
                      ? cur.cpu.sum() - prev.cpu.sum()
                      : 0;
  for (Proc& p : cur.procs) {
    auto it = prev_ticks.find(p.pid);
    uint64_t dproc = 0;
    if (it != prev_ticks.end() && p.ticks > it->second) {
      dproc = p.ticks - it->second;
    }
    double pct = dtot > 0 ? 100.0 * static_cast<double>(dproc) /
                                static_cast<double>(dtot)
                          : 0.0;
    p.cpu_pct = std::min(pct, 100.0);
  }

  std::string out;

  /* Uptime and load, from the kernel files. */
  double up = 0;
  {
    std::string text = read_file("/proc/uptime");
    auto f = split_ws(text);
    if (!f.empty()) {
      (void)std::from_chars(f[0].data(), f[0].data() + f[0].size(), up);
    }
  }
  double load[3] = {0, 0, 0};
  std::string loadavg = read_file("/proc/loadavg");
  {
    auto f = split_ws(loadavg);
    for (size_t k = 0; k < 3 && k < f.size(); k++) {
      (void)std::from_chars(f[k].data(), f[k].data() + f[k].size(), load[k]);
    }
  }
  time_t now = time(nullptr);
  tm broken{};
  char nowbuf[16] = "??:??:??";
  if (localtime_r(&now, &broken) != nullptr) {
    strftime(nowbuf, sizeof(nowbuf), "%H:%M:%S", &broken);
  }
  out += std::format(" top - {} up {},  load average: {:.2f}, {:.2f}, {:.2f}\n",
                     nowbuf, format_uptime_words(up), load[0], load[1],
                     load[2]);

  /* Task states. */
  size_t running = 0;
  size_t stopped = 0;
  size_t zombie = 0;
  for (const Proc& p : cur.procs) {
    if (p.state == 'R') {
      running++;
    } else if (p.state == 'T' || p.state == 't') {
      stopped++;
    } else if (p.state == 'Z') {
      zombie++;
    }
  }
  size_t total = cur.procs.size();
  size_t sleeping = total - running - stopped - zombie;
  out += std::format(
      "Tasks: {:>3} total, {:>3} running, {:>3} sleeping, {:>3} stopped, "
      "{:>3} zombie\n",
      total, running, sleeping, stopped, zombie);

  /* CPU split over the interval. Kernel reports nice/iowait/irq as 0. */
  double dt_total = static_cast<double>(dtot);
  auto share = [&](uint64_t now_v, uint64_t prev_v) {
    if (dt_total <= 0 || now_v < prev_v) {
      return 0.0;
    }
    return 100.0 * static_cast<double>(now_v - prev_v) / dt_total;
  };
  out += std::format(
      "%Cpu(s): {:5.1f} us, {:5.1f} sy, {:5.1f} ni, {:5.1f} id, {:5.1f} wa, "
      "{:5.1f} hi, {:5.1f} si, {:5.1f} st\n",
      share(cur.cpu.user, prev.cpu.user), share(cur.cpu.system, prev.cpu.system),
      share(cur.cpu.nice, prev.cpu.nice), share(cur.cpu.idle, prev.cpu.idle),
      share(cur.cpu.iowait, prev.cpu.iowait), share(cur.cpu.irq, prev.cpu.irq),
      share(cur.cpu.softirq, prev.cpu.softirq),
      share(cur.cpu.steal, prev.cpu.steal));

  MemInfo mi = read_meminfo();
  double mib = 1.0 / 1024.0;
  double total_mib = static_cast<double>(mi.total_kb) * mib;
  double free_mib = static_cast<double>(mi.free_kb) * mib;
  double avail_mib = static_cast<double>(mi.avail_kb) * mib;
  double used_mib = total_mib > free_mib ? total_mib - free_mib : 0.0;
  out += std::format(
      "MiB Mem : {:9.1f} total, {:9.1f} free, {:9.1f} used, {:9.1f} avail\n",
      total_mib, free_mib, used_mib, avail_mib);
  out += "\n";

  /* Busiest first, then by pid so the order is stable between frames. */
  std::sort(cur.procs.begin(), cur.procs.end(),
            [](const Proc& a, const Proc& b) {
              if (a.cpu_pct != b.cpu_pct) {
                return a.cpu_pct > b.cpu_pct;
              }
              return a.pid < b.pid;
            });

  out += std::format("{:>5} {:>5} {:<8} {:>3} {:>3} {:>4} {} {:>5} {:>9} {}\n",
                     "PID", "PPID", "USER", "PR", "NI", "THR", "S", "%CPU",
                     "TIME+", "COMMAND");

  size_t max_rows = cur.procs.size();
  if (limit_rows) {
    int avail = rows - kHeaderLines;
    max_rows = std::min(max_rows, static_cast<size_t>(std::max(avail, 1)));
  }
  for (size_t i = 0; i < max_rows; i++) {
    const Proc& p = cur.procs[i];
    out += std::format("{:>5} {:>5} {:<8} {:>3} {:>3} {:>4} {} {:>5.1f} {:>9} {}\n",
                       p.pid, p.ppid, uid_name(p.uid), p.priority, p.nice,
                       p.threads, p.state, p.cpu_pct, format_cpu_time(p.ticks),
                       p.name);
  }
  return out;
}

/* Terminal height, or 24 when stdout is not a terminal. */
int term_rows() {
  winsize ws{};
  if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) {
    return ws.ws_row;
  }
  return 24;
}

void emit(const std::string& text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fflush(stdout);
}

/* Wait up to |ms| for a key. Returns the key, 0 on timeout, or -1 when
 * stdin is gone (EOF or hangup), so the caller can stop reading keys. */
int wait_key(int ms) {
  pollfd pfd{};
  pfd.fd = 0;
  pfd.events = POLLIN;
  for (;;) {
    int r = poll(&pfd, 1, ms);
    if (r == 0) {
      return 0;
    }
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      return -1;
    }
    if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
      return -1;
    }
    unsigned char c = 0;
    ssize_t n = read(0, &c, 1);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return -1;
    }
    return c;
  }
}

/* Interactive top needs each key as it is typed, with no echo. Graphical
 * terminals stay cooked so the shell and SSH see a normal line discipline,
 * so top switches stdin itself and puts the saved mode back on exit. */
termios g_saved_tio{};
volatile sig_atomic_t g_restore_tio = 0;

void restore_tty() {
  if (g_restore_tio != 0) {
    (void)tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_tio);
    g_restore_tio = 0;
  }
}

void restore_tty_and_raise(int sig) {
  restore_tty();
  (void)signal(sig, SIG_DFL);
  (void)raise(sig);
}

class KeyMode {
 public:
  explicit KeyMode(bool enable) {
    if (!enable || !isatty(STDIN_FILENO) ||
        tcgetattr(STDIN_FILENO, &g_saved_tio) != 0) {
      return;
    }
    termios key = g_saved_tio;
    key.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO | ECHONL));
    key.c_cc[VMIN] = 1;
    key.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &key) != 0) {
      return;
    }
    g_restore_tio = 1;
    (void)signal(SIGINT, restore_tty_and_raise);
    (void)signal(SIGTERM, restore_tty_and_raise);
    (void)signal(SIGHUP, restore_tty_and_raise);
    (void)signal(SIGQUIT, restore_tty_and_raise);
  }

  KeyMode(const KeyMode&) = delete;
  KeyMode& operator=(const KeyMode&) = delete;

  ~KeyMode() { restore_tty(); }
};

class Top {
 public:
  explicit Top(const Options& opt) : opt_(opt) {}

  int run() {
    bool keys = !opt_.batch;
    int ms = static_cast<int>(opt_.delay_secs * 1000.0 + 0.5);
    if (ms < 100) {
      ms = 100;
    }

    KeyMode key_mode(keys);
    Snapshot prev = take_snapshot();
    for (long frame = 0; opt_.count < 0 || frame < opt_.count; frame++) {
      int key = 0;
      if (keys) {
        key = wait_key(ms);
        if (key < 0) {
          /* No usable stdin: keep sampling on the timer alone. */
          keys = false;
          key = 0;
        }
      } else {
        (void)poll(nullptr, 0, ms);
      }
      if (key == 'q' || key == 'Q') {
        break;
      }

      Snapshot cur = take_snapshot();
      int rows = term_rows();
      std::string text = render(prev, cur, rows, /*limit_rows=*/!opt_.batch);
      if (!opt_.batch) {
        emit("\x1b[H\x1b[2J");
      } else if (frame > 0) {
        emit("\n");
      }
      emit(text);
      prev = std::move(cur);
    }
    return 0;
  }

 private:
  Options opt_;
};

bool parse_args(int argc, char** argv, Options* opt) {
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return false;
    }
    if (a.size() < 2 || a[0] != '-') {
      std::println(stderr, "top: unexpected argument '{}'", a);
      usage();
      return false;
    }
    /* Flags cluster (-bn1); -n and -d take the rest of the word or the
     * next argument. */
    for (size_t k = 1; k < a.size(); k++) {
      char c = a[k];
      if (c == 'b') {
        opt->batch = true;
        continue;
      }
      if (c != 'n' && c != 'd') {
        std::println(stderr, "top: invalid option -- '{}'", c);
        usage();
        return false;
      }
      std::string_view value;
      if (k + 1 < a.size()) {
        value = a.substr(k + 1);
      } else if (i + 1 < argc) {
        value = argv[++i];
      } else {
        std::println(stderr, "top: option -{} requires an argument", c);
        usage();
        return false;
      }
      if (c == 'n') {
        long n = 0;
        if (!parse_int(value, &n) || n <= 0) {
          std::println(stderr, "top: invalid count '{}'", value);
          return false;
        }
        opt->count = n;
      } else {
        double d = 0;
        auto [ptr, ec] = std::from_chars(value.data(),
                                         value.data() + value.size(), d);
        if (ec != std::errc{} || ptr != value.data() + value.size() ||
            d <= 0) {
          std::println(stderr, "top: invalid delay '{}'", value);
          return false;
        }
        opt->delay_secs = d;
      }
      break; /* the rest of this word was consumed as the value */
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!parse_args(argc, argv, &opt)) {
    return 1;
  }
  return Top(opt).run();
}
