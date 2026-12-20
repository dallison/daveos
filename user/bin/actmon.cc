/*
 * /bin/actmon — activity monitor with a Fido/Retro console.
 *
 *   actmon [-b] [-n COUNT] [-d SECS]
 *
 * Shows per-CPU user/kernel/idle load, each process thread and its CPU
 * share, and per-interface packet/byte counts with packet and bit rates.
 * Interactive mode draws Retro table panels (color, titled borders, columns
 * spread across the terminal) and refreshes every SECS (default 1). q quits;
 * any other key refreshes at once. -b prints plain frames for logs and pipes.
 *
 * Data: /proc/stat, /proc/PID/task/TID/{stat,status}, /proc/<kthread>/stat,
 * and /sys/class/net/<if>/stats.
 */
#include "absl/status/status.h"
#include "co/coroutine.h"
#include "retro/app.h"
#include "retro/screen.h"
#include "retro/table_window.h"

#include <curses.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr uint64_t kTicksPerSec = 100;
constexpr uint32_t kKthreadPidBase = 0xc00000u;

struct CpuTicks {
  uint64_t user = 0;
  uint64_t nice = 0;
  uint64_t system = 0;
  uint64_t idle = 0;

  [[nodiscard]] uint64_t busy() const { return user + nice + system; }
  [[nodiscard]] uint64_t total() const { return busy() + idle; }
};

struct CpuLoad {
  std::string name;
  CpuTicks ticks;
  double user_pct = 0.0;
  double sys_pct = 0.0;
  double idle_pct = 0.0;
};

struct ThreadRow {
  uint32_t pid = 0;
  uint32_t tid = 0;
  uint32_t cpu = 0;
  char state = '?';
  uint64_t ticks = 0;
  double cpu_pct = 0.0;
  std::string name;
  bool kernel = false;
};

struct IfaceRow {
  std::string name;
  uint64_t rx_packets = 0;
  uint64_t tx_packets = 0;
  uint64_t rx_bytes = 0;
  uint64_t tx_bytes = 0;
  double rx_pps = 0.0;
  double tx_pps = 0.0;
  double rx_bps = 0.0;
  double tx_bps = 0.0;
};

struct Snapshot {
  double uptime = 0.0;
  uint64_t mono_ns = 0;
  CpuTicks all;
  std::vector<CpuLoad> cpus;
  std::vector<ThreadRow> threads;
  std::vector<IfaceRow> ifaces;
};

struct Options {
  bool batch = false;
  long count = -1;
  double delay_secs = 1.0;
};

[[nodiscard]] std::string read_file(std::string_view path) {
  std::string name(path);
  int fd = ::open(name.c_str(), O_RDONLY);
  if (fd < 0) {
    return {};
  }
  std::string out;
  std::array<char, 512> buf{};
  for (;;) {
    ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n <= 0) {
      break;
    }
    out.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(fd);
  return out;
}

[[nodiscard]] std::vector<std::string_view> split_ws(std::string_view s) {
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
[[nodiscard]] bool parse_int(std::string_view s, T* out) {
  T v{};
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return false;
  }
  *out = v;
  return true;
}

[[nodiscard]] uint64_t mono_ns() {
  timespec ts{};
  if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
}

[[nodiscard]] bool parse_cpu_fields(std::string_view line, CpuTicks* out) {
  auto f = split_ws(line);
  if (f.size() < 5) {
    return false;
  }
  (void)parse_int(f[1], &out->user);
  (void)parse_int(f[2], &out->nice);
  (void)parse_int(f[3], &out->system);
  (void)parse_int(f[4], &out->idle);
  return true;
}

void read_cpus(Snapshot* snap) {
  std::string text = read_file("/proc/stat");
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string_view line(text.data() + i, eol - i);
    if (line.starts_with("cpu ") || line.starts_with("cpu\t")) {
      (void)parse_cpu_fields(line, &snap->all);
    } else if (line.starts_with("cpu") && line.size() > 3 && line[3] >= '0' &&
               line[3] <= '9') {
      CpuLoad cpu;
      auto sp = line.find(' ');
      cpu.name = std::string(sp == std::string_view::npos ? line
                                                          : line.substr(0, sp));
      (void)parse_cpu_fields(line, &cpu.ticks);
      snap->cpus.push_back(std::move(cpu));
    }
    i = eol + 1;
  }
}

[[nodiscard]] bool parse_stat_ticks(std::string_view text, ThreadRow* row) {
  size_t open = text.find('(');
  size_t close = text.rfind(')');
  if (open == std::string_view::npos || close == std::string_view::npos ||
      close < open) {
    return false;
  }
  row->name = std::string(text.substr(open + 1, close - open - 1));
  auto f = split_ws(text.substr(close + 1));
  /* state ... utime stime ... after the comm field. */
  if (f.size() < 13) {
    return false;
  }
  row->state = f[0].empty() ? '?' : f[0][0];
  uint64_t ut = 0;
  uint64_t st = 0;
  (void)parse_int(f[11], &ut);
  (void)parse_int(f[12], &st);
  row->ticks = ut + st;
  if (f.size() >= 34) {
    (void)parse_int(f[33], &row->cpu);
  }
  return true;
}

void read_status_cpu(std::string_view path, ThreadRow* row) {
  std::string text = read_file(path);
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    std::string_view line(text.data() + i, eol - i);
    if (line.starts_with("CPU:")) {
      auto f = split_ws(line.substr(4));
      if (!f.empty()) {
        (void)parse_int(f[0], &row->cpu);
      }
      return;
    }
    i = eol + 1;
  }
}

void add_user_threads(uint32_t pid, Snapshot* snap) {
  std::string task_dir = std::format("/proc/{}/task", pid);
  DIR* dir = ::opendir(task_dir.c_str());
  if (dir == nullptr) {
    return;
  }
  while (struct dirent* dent = ::readdir(dir)) {
    uint32_t tid = 0;
    if (!parse_int(dent->d_name, &tid)) {
      continue;
    }
    ThreadRow row;
    row.pid = pid;
    row.tid = tid;
    std::string base = std::format("/proc/{}/task/{}", pid, tid);
    std::string stat = read_file(base + "/stat");
    if (stat.empty() || !parse_stat_ticks(stat, &row)) {
      continue;
    }
    read_status_cpu(base + "/status", &row);
    snap->threads.push_back(std::move(row));
  }
  ::closedir(dir);
}

void add_kthread(uint32_t pid, Snapshot* snap) {
  ThreadRow row;
  row.pid = pid;
  row.tid = pid;
  row.kernel = true;
  std::string stat = read_file(std::format("/proc/{}/stat", pid));
  if (stat.empty() || !parse_stat_ticks(stat, &row)) {
    return;
  }
  read_status_cpu(std::format("/proc/{}/status", pid), &row);
  snap->threads.push_back(std::move(row));
}

void read_threads(Snapshot* snap) {
  DIR* dir = ::opendir("/proc");
  if (dir == nullptr) {
    return;
  }
  while (struct dirent* dent = ::readdir(dir)) {
    uint32_t pid = 0;
    if (!parse_int(dent->d_name, &pid)) {
      continue;
    }
    if (pid >= kKthreadPidBase) {
      add_kthread(pid, snap);
    } else {
      add_user_threads(pid, snap);
    }
  }
  ::closedir(dir);
}

[[nodiscard]] uint64_t kv_u64(std::string_view text, std::string_view key) {
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string_view::npos) {
      eol = text.size();
    }
    std::string_view line(text.data() + i, eol - i);
    if (line.starts_with(key) && line.size() > key.size() &&
        line[key.size()] == ' ') {
      uint64_t v = 0;
      (void)parse_int(line.substr(key.size() + 1), &v);
      return v;
    }
    i = eol + 1;
  }
  return 0;
}

void read_ifaces(Snapshot* snap) {
  DIR* dir = ::opendir("/sys/class/net");
  if (dir == nullptr) {
    return;
  }
  while (struct dirent* dent = ::readdir(dir)) {
    if (dent->d_name[0] == '.') {
      continue;
    }
    IfaceRow row;
    row.name = dent->d_name;
    std::string stats =
        read_file(std::format("/sys/class/net/{}/stats", row.name));
    row.rx_packets = kv_u64(stats, "rx_packets");
    row.tx_packets = kv_u64(stats, "tx_packets");
    row.rx_bytes = kv_u64(stats, "rx_bytes");
    row.tx_bytes = kv_u64(stats, "tx_bytes");
    snap->ifaces.push_back(std::move(row));
  }
  ::closedir(dir);
  std::sort(snap->ifaces.begin(), snap->ifaces.end(),
            [](const IfaceRow& a, const IfaceRow& b) { return a.name < b.name; });
}

[[nodiscard]] Snapshot take_snapshot() {
  Snapshot snap;
  snap.mono_ns = mono_ns();
  std::string up = read_file("/proc/uptime");
  auto f = split_ws(up);
  if (!f.empty()) {
    (void)std::from_chars(f[0].data(), f[0].data() + f[0].size(), snap.uptime);
  }
  read_cpus(&snap);
  read_threads(&snap);
  read_ifaces(&snap);
  return snap;
}

void fill_cpu_pct(CpuLoad* cpu, const CpuTicks& prev) {
  uint64_t dt = cpu->ticks.total() > prev.total()
                    ? cpu->ticks.total() - prev.total()
                    : 0;
  auto share = [&](uint64_t now, uint64_t old) {
    if (dt == 0 || now < old) {
      return 0.0;
    }
    return 100.0 * static_cast<double>(now - old) / static_cast<double>(dt);
  };
  cpu->user_pct = share(cpu->ticks.user + cpu->ticks.nice, prev.user + prev.nice);
  cpu->sys_pct = share(cpu->ticks.system, prev.system);
  cpu->idle_pct = share(cpu->ticks.idle, prev.idle);
}

void apply_deltas(const Snapshot& prev, Snapshot* cur) {
  CpuLoad all;
  all.name = "all";
  all.ticks = cur->all;
  fill_cpu_pct(&all, prev.all);
  cur->cpus.insert(cur->cpus.begin(), all);

  for (CpuLoad& cpu : cur->cpus) {
    if (cpu.name == "all") {
      continue;
    }
    const CpuLoad* old = nullptr;
    for (const CpuLoad& p : prev.cpus) {
      if (p.name == cpu.name) {
        old = &p;
        break;
      }
    }
    if (old != nullptr) {
      fill_cpu_pct(&cpu, old->ticks);
    }
  }

  uint32_t ncpu = 0;
  for (const CpuLoad& cpu : cur->cpus) {
    if (cpu.name != "all") {
      ncpu++;
    }
  }
  if (ncpu == 0) {
    ncpu = 1;
  }
  uint64_t dt_all =
      cur->all.total() > prev.all.total() ? cur->all.total() - prev.all.total()
                                          : 0;
  double per_cpu_ticks =
      dt_all == 0 ? 0.0
                  : static_cast<double>(dt_all) / static_cast<double>(ncpu);

  std::unordered_map<uint64_t, uint64_t> prev_ticks;
  prev_ticks.reserve(prev.threads.size());
  for (const ThreadRow& t : prev.threads) {
    uint64_t key = (static_cast<uint64_t>(t.pid) << 32) | t.tid;
    prev_ticks.emplace(key, t.ticks);
  }
  for (ThreadRow& t : cur->threads) {
    uint64_t key = (static_cast<uint64_t>(t.pid) << 32) | t.tid;
    auto it = prev_ticks.find(key);
    uint64_t d = 0;
    if (it != prev_ticks.end() && t.ticks > it->second) {
      d = t.ticks - it->second;
    }
    t.cpu_pct = per_cpu_ticks > 0.0
                    ? 100.0 * static_cast<double>(d) / per_cpu_ticks
                    : 0.0;
  }
  std::sort(cur->threads.begin(), cur->threads.end(),
            [](const ThreadRow& a, const ThreadRow& b) {
              if (a.cpu_pct != b.cpu_pct) {
                return a.cpu_pct > b.cpu_pct;
              }
              if (a.pid != b.pid) {
                return a.pid < b.pid;
              }
              return a.tid < b.tid;
            });

  double secs = 0.0;
  if (cur->mono_ns > prev.mono_ns) {
    secs = static_cast<double>(cur->mono_ns - prev.mono_ns) / 1e9;
  }
  for (IfaceRow& iface : cur->ifaces) {
    const IfaceRow* old = nullptr;
    for (const IfaceRow& p : prev.ifaces) {
      if (p.name == iface.name) {
        old = &p;
        break;
      }
    }
    if (old == nullptr || secs <= 0.0) {
      continue;
    }
    auto rate = [&](uint64_t now, uint64_t was) {
      return now >= was ? static_cast<double>(now - was) / secs : 0.0;
    };
    iface.rx_pps = rate(iface.rx_packets, old->rx_packets);
    iface.tx_pps = rate(iface.tx_packets, old->tx_packets);
    iface.rx_bps = rate(iface.rx_bytes, old->rx_bytes) * 8.0;
    iface.tx_bps = rate(iface.tx_bytes, old->tx_bytes) * 8.0;
  }
}

[[nodiscard]] std::string format_time(uint64_t ticks) {
  uint64_t mins = ticks / (60 * kTicksPerSec);
  uint64_t secs = (ticks / kTicksPerSec) % 60;
  uint64_t cs = ticks % kTicksPerSec;
  return std::format("{}:{:02}.{:02}", mins, secs, cs);
}

class BatchView {
 public:
  static void print(const Snapshot& s, size_t max_threads) {
    std::println("Activity Monitor  up {:.1f}s  {} threads  {} interfaces",
                 s.uptime, s.threads.size(), s.ifaces.size());
    std::println("{:<6} {:>7} {:>7} {:>7}", "CPU", "user%", "sys%", "idle%");
    for (const CpuLoad& cpu : s.cpus) {
      std::println("{:<6} {:7.1f} {:7.1f} {:7.1f}", cpu.name, cpu.user_pct,
                   cpu.sys_pct, cpu.idle_pct);
    }
    std::println("");
    std::println("{:>7} {:>5} {:>3} {} {:>6} {:>9} {}", "PID", "TID", "CPU", "S",
                 "%CPU", "TIME", "COMMAND");
    size_t n = std::min(max_threads, s.threads.size());
    for (size_t i = 0; i < n; i++) {
      const ThreadRow& t = s.threads[i];
      std::println("{:7} {:5} {:3} {} {:6.1f} {:>9} {}", t.pid, t.tid, t.cpu,
                   t.state, t.cpu_pct, format_time(t.ticks), t.name);
    }
    std::println("");
    std::println("{:<12} {:>8} {:>8} {:>10} {:>10} {:>7} {:>7} {:>9} {:>9}",
                 "IFACE", "rxpkt", "txpkt", "rxbyt", "txbyt", "rxpps", "txpps",
                 "rxbps", "txbps");
    for (const IfaceRow& iface : s.ifaces) {
      std::println(
          "{:<12} {:8} {:8} {:10} {:10} {:7.1f} {:7.1f} {:9.0f} {:9.0f}",
          iface.name, iface.rx_packets, iface.tx_packets, iface.rx_bytes,
          iface.tx_bytes, iface.rx_pps, iface.tx_pps, iface.rx_bps,
          iface.tx_bps);
    }
  }
};

[[nodiscard]] int load_color(double pct) {
  if (pct >= 80.0) {
    return retro::kColorPairRed;
  }
  if (pct >= 40.0) {
    return retro::kColorPairYellow;
  }
  if (pct > 0.0) {
    return retro::kColorPairGreen;
  }
  return retro::kColorPairNormal;
}

[[nodiscard]] int idle_color(double pct) {
  if (pct >= 80.0) {
    return retro::kColorPairGreen;
  }
  if (pct >= 40.0) {
    return retro::kColorPairYellow;
  }
  return retro::kColorPairRed;
}

[[nodiscard]] int rate_color(double rate) {
  return rate > 0.0 ? retro::kColorPairGreen : retro::kColorPairRed;
}

struct PaneLayout {
  int cpu_nlines = 0;
  int thread_y = 0;
  int thread_nlines = 0;
  int net_y = 0;
  int net_nlines = 0;
};

/* Retro tables draw titles on row 1, a separator on row 2, data from row 3,
 * and keep the last row for the bottom border. */
[[nodiscard]] int table_capacity(int nlines) {
  int cap = nlines - 4;
  return cap > 0 ? cap : 0;
}

[[nodiscard]] PaneLayout pane_layout(int height, int cpu_rows, int net_rows) {
  int body = height > 1 ? height - 1 : 1;
  int cpu = 4 + (cpu_rows > 1 ? cpu_rows : 1);
  int net = 4 + (net_rows > 1 ? net_rows : 1);
  if (cpu < 6) {
    cpu = 6;
  }
  if (net < 6) {
    net = 6;
  }
  int min_threads = 7;
  if (cpu + net + min_threads > body) {
    int overflow = cpu + net + min_threads - body;
    int net_cut = net - 6;
    if (net_cut > overflow) {
      net_cut = overflow;
    }
    net -= net_cut;
    overflow -= net_cut;
    int cpu_cut = cpu - 6;
    if (cpu_cut > overflow) {
      cpu_cut = overflow;
    }
    cpu -= cpu_cut;
  }
  int threads = body - cpu - net;
  if (threads < 6) {
    threads = 6;
  }
  return PaneLayout{
      .cpu_nlines = cpu,
      .thread_y = 1 + cpu,
      .thread_nlines = threads,
      .net_y = 1 + cpu + threads,
      .net_nlines = height - (1 + cpu + threads),
  };
}

class ActmonApp : public retro::Application {
 public:
  ActmonApp() : Application(24, 80) {}
  absl::Status Init() override { return absl::OkStatus(); }
  retro::Screen& screen() { return screen_; }
};

class CpuWindow : public retro::TableWindow {
 public:
  CpuWindow(retro::Screen* screen, const PaneLayout& panes)
      : TableWindow(screen,
                    {.title = "[1] CPUs",
                     .nlines = panes.cpu_nlines,
                     .ncols = screen->Width(),
                     .y = 1,
                     .x = 0},
                    {"cpu", "user%", "sys%", "idle%"}) {
    display_table_.SortBy(0);
  }

  void Populate(const Snapshot& s) {
    display_table_.Clear();
    int cap = table_capacity(Height());
    int n = 0;
    for (const CpuLoad& cpu : s.cpus) {
      if (n >= cap) {
        break;
      }
      display_table_.AddRow();
      n++;
      display_table_.SetCell(
          0, retro::Table::MakeCell(std::format("{:<4}", cpu.name),
                                    retro::kColorPairCyan));
      display_table_.SetCell(
          1, retro::Table::MakeCell(std::format("{:>5.1f}", cpu.user_pct),
                                    load_color(cpu.user_pct)));
      display_table_.SetCell(
          2, retro::Table::MakeCell(std::format("{:>5.1f}", cpu.sys_pct),
                                    load_color(cpu.sys_pct)));
      display_table_.SetCell(
          3, retro::Table::MakeCell(std::format("{:>5.1f}", cpu.idle_pct),
                                    idle_color(cpu.idle_pct)));
    }
    Draw();
  }

 private:
  void RunnerCoroutine(co::Coroutine*) override {}
};

class ThreadWindow : public retro::TableWindow {
 public:
  ThreadWindow(retro::Screen* screen, const PaneLayout& panes)
      : TableWindow(screen,
                    {.title = "[2] Threads",
                     .nlines = panes.thread_nlines,
                     .ncols = screen->Width(),
                     .y = panes.thread_y,
                     .x = 0},
                    {"pid", "tid", "cpu", "s", "%cpu", "time", "command"}) {
    display_table_.SortBy(4, [](const std::string& a, const std::string& b) {
      return std::strtod(a.c_str(), nullptr) > std::strtod(b.c_str(), nullptr);
    });
  }

  void Populate(const Snapshot& s) {
    display_table_.Clear();
    int cap = table_capacity(Height());
    int n = 0;
    for (const ThreadRow& t : s.threads) {
      if (n >= cap) {
        break;
      }
      display_table_.AddRow();
      n++;
      int name_color =
          t.kernel ? retro::kColorPairCyan : retro::kColorPairNormal;
      display_table_.SetCell(
          0, retro::Table::MakeCell(std::format("{:>5}", t.pid), name_color));
      display_table_.SetCell(
          1, retro::Table::MakeCell(std::format("{:>5}", t.tid), name_color));
      display_table_.SetCell(
          2, retro::Table::MakeCell(std::format("{:>3}", t.cpu), name_color));
      display_table_.SetCell(
          3, retro::Table::MakeCell(std::format("{:<1}", t.state), name_color));
      display_table_.SetCell(
          4, retro::Table::MakeCell(std::format("{:>5.1f}", t.cpu_pct),
                                    load_color(t.cpu_pct)));
      display_table_.SetCell(
          5, retro::Table::MakeCell(std::format("{:>8}", format_time(t.ticks)),
                                    name_color));
      display_table_.SetCell(
          6, retro::Table::MakeCell(std::format("{:<12}", t.name), name_color));
    }
    Draw();
  }

 private:
  void RunnerCoroutine(co::Coroutine*) override {}
};

class NetWindow : public retro::TableWindow {
 public:
  NetWindow(retro::Screen* screen, const PaneLayout& panes)
      : TableWindow(screen,
                    {.title = "[3] Network",
                     .nlines = panes.net_nlines,
                     .ncols = screen->Width(),
                     .y = panes.net_y,
                     .x = 0},
                    {"iface", "rxpkt", "txpkt", "rxbyt", "txbyt", "rxpps",
                     "txpps", "rxbps", "txbps"}) {
    display_table_.SortBy(0);
  }

  void Populate(const Snapshot& s) {
    display_table_.Clear();
    int cap = table_capacity(Height());
    int n = 0;
    for (const IfaceRow& iface : s.ifaces) {
      if (n >= cap) {
        break;
      }
      display_table_.AddRow();
      n++;
      display_table_.SetCell(
          0, retro::Table::MakeCell(std::format("{:<11}", iface.name),
                                    retro::kColorPairCyan));
      display_table_.SetCell(
          1, retro::Table::MakeCell(std::format("{:>6}", iface.rx_packets)));
      display_table_.SetCell(
          2, retro::Table::MakeCell(std::format("{:>6}", iface.tx_packets)));
      display_table_.SetCell(
          3, retro::Table::MakeCell(std::format("{:>8}", iface.rx_bytes)));
      display_table_.SetCell(
          4, retro::Table::MakeCell(std::format("{:>8}", iface.tx_bytes)));
      display_table_.SetCell(
          5, retro::Table::MakeCell(std::format("{:>6.1f}", iface.rx_pps),
                                    rate_color(iface.rx_pps)));
      display_table_.SetCell(
          6, retro::Table::MakeCell(std::format("{:>6.1f}", iface.tx_pps),
                                    rate_color(iface.tx_pps)));
      display_table_.SetCell(
          7, retro::Table::MakeCell(std::format("{:>8.0f}", iface.rx_bps),
                                    rate_color(iface.rx_bps)));
      display_table_.SetCell(
          8, retro::Table::MakeCell(std::format("{:>8.0f}", iface.tx_bps),
                                    rate_color(iface.tx_bps)));
    }
    Draw();
  }

 private:
  void RunnerCoroutine(co::Coroutine*) override {}
};

class RetroView {
 public:
  RetroView() = default;
  RetroView(const RetroView&) = delete;
  RetroView& operator=(const RetroView&) = delete;

  [[nodiscard]] bool open() {
    app_.screen().Open();
    if (app_.screen().Width() < 80 || app_.screen().Height() < 24) {
      app_.screen().Close();
      std::println(stderr, "actmon: need at least 80 cols by 24 rows");
      return false;
    }
    ::curs_set(0);
    draw_title();
    Snapshot hint = take_snapshot();
    int cpu_rows = 1 + static_cast<int>(hint.cpus.size());
    int net_rows = static_cast<int>(hint.ifaces.size());
    if (net_rows < 2) {
      net_rows = 2;
    }
    PaneLayout panes =
        pane_layout(app_.screen().Height(), cpu_rows, net_rows);
    cpus_ = std::make_unique<CpuWindow>(&app_.screen(), panes);
    threads_ = std::make_unique<ThreadWindow>(&app_.screen(), panes);
    net_ = std::make_unique<NetWindow>(&app_.screen(), panes);
    open_ = true;
    return true;
  }

  void close() {
    net_.reset();
    threads_.reset();
    cpus_.reset();
    if (open_) {
      app_.screen().Close();
      open_ = false;
    }
  }

  ~RetroView() { close(); }

  void draw(const Snapshot& s) {
    draw_title();
    cpus_->Populate(s);
    threads_->Populate(s);
    net_->Populate(s);
  }

  [[nodiscard]] int wait_key(int ms) {
    ::timeout(ms);
    return ::getch();
  }

 private:
  void draw_title() {
    app_.screen().PrintInMiddle(0, "ActMon Console", retro::kColorPairCyan);
    std::string help = "q quit";
    int col = app_.screen().Width() - static_cast<int>(help.size());
    if (col < 0) {
      col = 0;
    }
    app_.screen().PrintAt(0, col, help, retro::kColorPairMagenta);
  }

  ActmonApp app_;
  std::unique_ptr<CpuWindow> cpus_;
  std::unique_ptr<ThreadWindow> threads_;
  std::unique_ptr<NetWindow> net_;
  bool open_ = false;
};

class Actmon {
 public:
  explicit Actmon(Options opt) : opt_(opt) {}

  [[nodiscard]] int run() {
    int ms = static_cast<int>(opt_.delay_secs * 1000.0 + 0.5);
    if (ms < 100) {
      ms = 100;
    }

    bool interactive = !opt_.batch && ::isatty(0) && ::isatty(1);
    RetroView ui;
    if (interactive && !ui.open()) {
      interactive = false;
    }

    Snapshot prev = take_snapshot();
    for (long frame = 0; opt_.count < 0 || frame < opt_.count; frame++) {
      if (interactive) {
        int key = ui.wait_key(ms);
        if (key == 'q' || key == 'Q') {
          break;
        }
      } else {
        timespec ts{};
        ts.tv_sec = ms / 1000;
        ts.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
        ::nanosleep(&ts, nullptr);
      }

      Snapshot cur = take_snapshot();
      apply_deltas(prev, &cur);
      if (interactive) {
        ui.draw(cur);
      } else {
        if (frame > 0) {
          std::println("");
        }
        BatchView::print(cur, 40);
      }
      prev = std::move(cur);
    }
    return 0;
  }

 private:
  Options opt_;
};

void usage() {
  std::println(stderr, "usage: actmon [-b] [-n COUNT] [-d SECS]");
  std::println(stderr, "  -b       batch mode (plain frames, no Curio)");
  std::println(stderr, "  -n COUNT stop after COUNT frames");
  std::println(stderr, "  -d SECS  seconds between frames (default 1)");
}

[[nodiscard]] std::optional<Options> parse_args(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return std::nullopt;
    }
    if (a == "-b") {
      opt.batch = true;
      continue;
    }
    if (a == "-n" || a == "-d") {
      if (i + 1 >= argc) {
        usage();
        return std::nullopt;
      }
      std::string_view value = argv[++i];
      if (a == "-n") {
        long n = 0;
        if (!parse_int(value, &n) || n <= 0) {
          std::println(stderr, "actmon: invalid count '{}'", value);
          return std::nullopt;
        }
        opt.count = n;
      } else {
        double d = 0;
        auto [ptr, ec] =
            std::from_chars(value.data(), value.data() + value.size(), d);
        if (ec != std::errc{} || ptr != value.data() + value.size() ||
            d <= 0) {
          std::println(stderr, "actmon: invalid delay '{}'", value);
          return std::nullopt;
        }
        opt.delay_secs = d;
      }
      continue;
    }
    std::println(stderr, "actmon: unexpected argument '{}'", a);
    usage();
    return std::nullopt;
  }
  return opt;
}

}  // namespace

int main(int argc, char** argv) {
  auto opt = parse_args(argc, argv);
  if (!opt) {
    return 1;
  }
  return Actmon(*opt).run();
}
