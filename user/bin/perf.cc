/*
 * /bin/perf — record and report system performance.
 *
 *   perf stat [command [args...]]
 *   perf record [-a] [-F hz] [-p pid] [-o file] [command [args...]]
 *   perf report [-i file] [-g]
 *
 * Samples come from the kernel timer IRQ via /proc/perf. Counters for
 * `stat` come from /proc/kstat (PMU cycles/instructions, context switches,
 * syscalls, faults).
 */
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

volatile sig_atomic_t g_stop = 0;

void on_sigint(int) { g_stop = 1; }

void usage() {
  std::println(stderr, "usage: perf stat [command [args...]]");
  std::println(stderr,
               "       perf record [-a] [-F hz] [-p pid] [-o file] "
               "[command [args...]]");
  std::println(stderr, "       perf report [-i file] [-g]");
}

[[nodiscard]] std::optional<uint64_t> parse_u64(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  uint64_t v = 0;
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return std::nullopt;
  }
  return v;
}

[[nodiscard]] std::optional<uint64_t> parse_hex(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  uint64_t v = 0;
  auto [ptr, ec] =
      std::from_chars(s.data(), s.data() + s.size(), v, 16);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return std::nullopt;
  }
  return v;
}

[[nodiscard]] bool write_all(int fd, std::string_view data) {
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = ::write(fd, data.data() + off, data.size() - off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

[[nodiscard]] std::optional<std::string> read_file(const char* path) {
  int fd = ::open(path, O_RDONLY);
  if (fd < 0) {
    return std::nullopt;
  }
  std::string out;
  char buf[4096];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      ::close(fd);
      return std::nullopt;
    }
    if (n == 0) {
      break;
    }
    out.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);
  return out;
}

[[nodiscard]] bool write_proc_perf(std::string_view cmd) {
  int fd = ::open("/proc/perf", O_WRONLY);
  if (fd < 0) {
    std::println(stderr, "perf: cannot open /proc/perf");
    return false;
  }
  bool ok = write_all(fd, cmd);
  ::close(fd);
  if (!ok) {
    std::println(stderr, "perf: write /proc/perf failed");
  }
  return ok;
}

struct KStat {
  uint64_t uptime_ns = 0;
  uint64_t ctxt = 0;
  uint64_t syscall_count = 0;
  uint64_t fault_count = 0;
  uint64_t pmu = 0;
  uint64_t pmu_cycles = 0;
  uint64_t pmu_inst = 0;
  uint64_t pmu_l1d_refill = 0;
  uint64_t pmu_l2d_refill = 0;
  uint64_t pmu_tlb_refill = 0;
  uint64_t user_ticks = 0;
  uint64_t system_ticks = 0;
  uint64_t idle_ticks = 0;
};

[[nodiscard]] std::optional<KStat> read_kstat() {
  auto text = read_file("/proc/kstat");
  if (!text) {
    return std::nullopt;
  }
  KStat s;
  size_t i = 0;
  while (i < text->size()) {
    size_t start = i;
    while (i < text->size() && (*text)[i] != '\n') {
      i++;
    }
    std::string_view line(text->data() + start, i - start);
    if (i < text->size()) {
      i++;
    }
    size_t sp = line.find(' ');
    if (sp == std::string_view::npos) {
      continue;
    }
    std::string_view key = line.substr(0, sp);
    auto val = parse_u64(line.substr(sp + 1));
    if (!val) {
      continue;
    }
    if (key == "uptime_ns") {
      s.uptime_ns = *val;
    } else if (key == "ctxt") {
      s.ctxt = *val;
    } else if (key == "syscall_count") {
      s.syscall_count = *val;
    } else if (key == "fault_count") {
      s.fault_count = *val;
    } else if (key == "pmu") {
      s.pmu = *val;
    } else if (key == "pmu_cycles") {
      s.pmu_cycles = *val;
    } else if (key == "pmu_inst") {
      s.pmu_inst = *val;
    } else if (key == "pmu_l1d_refill") {
      s.pmu_l1d_refill = *val;
    } else if (key == "pmu_l2d_refill") {
      s.pmu_l2d_refill = *val;
    } else if (key == "pmu_tlb_refill") {
      s.pmu_tlb_refill = *val;
    } else if (key == "user_ticks") {
      s.user_ticks = *val;
    } else if (key == "system_ticks") {
      s.system_ticks = *val;
    } else if (key == "idle_ticks") {
      s.idle_ticks = *val;
    }
  }
  return s;
}

uint64_t delta(uint64_t now, uint64_t prev) {
  return now >= prev ? now - prev : 0;
}

double ns_to_s(uint64_t ns) { return static_cast<double>(ns) / 1e9; }

int run_command(const std::vector<std::string>& cmd, pid_t* child_out) {
  std::vector<char*> argv;
  for (const auto& s : cmd) {
    argv.push_back(const_cast<char*>(s.c_str()));
  }
  argv.push_back(nullptr);
  pid_t pid = ::fork();
  if (pid < 0) {
    std::println(stderr, "perf: fork failed");
    return -1;
  }
  if (pid == 0) {
    ::execvp(argv[0], argv.data());
    std::println(stderr, "perf: {}: exec failed", cmd[0]);
    ::_exit(127);
  }
  if (child_out != nullptr) {
    *child_out = pid;
  }
  return 0;
}

int wait_child(pid_t pid) {
  int st = 0;
  if (::waitpid(pid, &st, 0) < 0) {
    return 1;
  }
  if (WIFEXITED(st)) {
    return WEXITSTATUS(st);
  }
  return 1;
}

void print_stat(const KStat& before, const KStat& after, double elapsed) {
  uint64_t cycles = delta(after.pmu_cycles, before.pmu_cycles);
  uint64_t inst = delta(after.pmu_inst, before.pmu_inst);
  std::println("");
  std::println(" Performance counter stats");
  std::println("");
  std::println("  {:>18.6f}  seconds time elapsed", elapsed);
  std::println("  {:>18}  context-switches", delta(after.ctxt, before.ctxt));
  std::println("  {:>18}  syscalls",
               delta(after.syscall_count, before.syscall_count));
  std::println("  {:>18}  page-faults",
               delta(after.fault_count, before.fault_count));
  std::println("  {:>18}  user-ticks",
               delta(after.user_ticks, before.user_ticks));
  std::println("  {:>18}  system-ticks",
               delta(after.system_ticks, before.system_ticks));
  if (after.pmu != 0) {
    std::println("  {:>18}  cycles", cycles);
    std::println("  {:>18}  instructions", inst);
    if (cycles != 0) {
      std::println("  {:>18.3f}  insn per cycle",
                   static_cast<double>(inst) / static_cast<double>(cycles));
    }
    std::println("  {:>18}  L1-dcache-refills",
                 delta(after.pmu_l1d_refill, before.pmu_l1d_refill));
    std::println("  {:>18}  L2-dcache-refills",
                 delta(after.pmu_l2d_refill, before.pmu_l2d_refill));
    std::println("  {:>18}  dTLB-refills",
                 delta(after.pmu_tlb_refill, before.pmu_tlb_refill));
  } else {
    std::println("  {:>18}  PMU unavailable", "-");
  }
  std::println("");
}

int cmd_stat(int argc, char** argv) {
  std::vector<std::string> cmd;
  for (int i = 0; i < argc; i++) {
    cmd.emplace_back(argv[i]);
  }
  auto before = read_kstat();
  if (!before) {
    std::println(stderr, "perf: cannot read /proc/kstat");
    return 1;
  }
  timespec t0{};
  timespec t1{};
  (void)::clock_gettime(CLOCK_MONOTONIC, &t0);
  int rc = 0;
  if (cmd.empty()) {
    auto after = before;
    (void)::clock_gettime(CLOCK_MONOTONIC, &t1);
    print_stat(*before, *after, 0.0);
    return 0;
  }
  pid_t child = 0;
  if (run_command(cmd, &child) < 0) {
    return 1;
  }
  rc = wait_child(child);
  (void)::clock_gettime(CLOCK_MONOTONIC, &t1);
  auto after = read_kstat();
  if (!after) {
    std::println(stderr, "perf: cannot read /proc/kstat");
    return 1;
  }
  double elapsed =
      (static_cast<double>(t1.tv_sec) - static_cast<double>(t0.tv_sec)) +
      (static_cast<double>(t1.tv_nsec) - static_cast<double>(t0.tv_nsec)) /
          1e9;
  print_stat(*before, *after, elapsed);
  return rc;
}

struct RecordOpt {
  bool all = false;
  uint32_t hz = 100;
  uint32_t pid = 0;
  std::string out = "perf.data";
  std::vector<std::string> cmd;
};

std::optional<RecordOpt> parse_record(int argc, char** argv) {
  RecordOpt o;
  int i = 0;
  while (i < argc) {
    std::string_view a = argv[i];
    if (a == "-a") {
      o.all = true;
      i++;
    } else if (a == "-F" && i + 1 < argc) {
      auto v = parse_u64(argv[i + 1]);
      if (!v || *v == 0 || *v > 1000) {
        std::println(stderr, "perf: -F hz must be 1..1000");
        return std::nullopt;
      }
      o.hz = static_cast<uint32_t>(*v);
      i += 2;
    } else if (a == "-p" && i + 1 < argc) {
      auto v = parse_u64(argv[i + 1]);
      if (!v || *v == 0) {
        std::println(stderr, "perf: -p pid must be a positive pid");
        return std::nullopt;
      }
      o.pid = static_cast<uint32_t>(*v);
      i += 2;
    } else if (a == "-o" && i + 1 < argc) {
      o.out = argv[i + 1];
      i += 2;
    } else if (a == "--") {
      i++;
      break;
    } else if (!a.empty() && a[0] == '-') {
      std::println(stderr, "perf: unknown record option {}", a);
      return std::nullopt;
    } else {
      break;
    }
  }
  for (; i < argc; i++) {
    o.cmd.emplace_back(argv[i]);
  }
  if (!o.all && o.pid == 0 && o.cmd.empty()) {
    std::println(stderr, "perf: record needs a command, -p pid, or -a");
    return std::nullopt;
  }
  return o;
}

int cmd_record(int argc, char** argv) {
  auto opt = parse_record(argc, argv);
  if (!opt) {
    usage();
    return 1;
  }
  pid_t child = 0;
  uint32_t pid = opt->pid;
  if (!opt->cmd.empty()) {
    if (run_command(opt->cmd, &child) < 0) {
      return 1;
    }
    pid = static_cast<uint32_t>(child);
  }

  char start[64];
  if (pid != 0 && !opt->all) {
    std::snprintf(start, sizeof(start), "start pid=%u hz=%u\n", pid, opt->hz);
  } else {
    std::snprintf(start, sizeof(start), "start hz=%u\n", opt->hz);
  }
  if (!write_proc_perf(start)) {
    if (child > 0) {
      (void)wait_child(child);
    }
    return 1;
  }

  int rc = 0;
  if (child > 0) {
    rc = wait_child(child);
  } else {
    g_stop = 0;
    ::signal(SIGINT, on_sigint);
    std::println(stderr, "perf: recording; press Ctrl-C to stop");
    while (g_stop == 0) {
      timespec ts{.tv_sec = 0, .tv_nsec = 100000000};
      (void)::nanosleep(&ts, nullptr);
    }
  }

  if (!write_proc_perf("stop\n")) {
    return 1;
  }
  auto data = read_file("/proc/perf");
  if (!data) {
    std::println(stderr, "perf: cannot read /proc/perf");
    return 1;
  }
  int fd = ::open(opt->out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    std::println(stderr, "perf: cannot write {}", opt->out);
    return 1;
  }
  bool ok = write_all(fd, *data);
  ::close(fd);
  if (!ok) {
    std::println(stderr, "perf: write {} failed", opt->out);
    return 1;
  }

  uint64_t samples = 0;
  uint64_t lost = 0;
  size_t i = 0;
  while (i < data->size()) {
    size_t start_i = i;
    while (i < data->size() && (*data)[i] != '\n') {
      i++;
    }
    std::string_view line(data->data() + start_i, i - start_i);
    if (i < data->size()) {
      i++;
    }
    if (line.starts_with("samples ")) {
      if (auto v = parse_u64(line.substr(8))) {
        samples = *v;
      }
    } else if (line.starts_with("lost ")) {
      if (auto v = parse_u64(line.substr(5))) {
        lost = *v;
      }
    }
  }
  std::println(stderr, "[ perf record: wrote {} ({} samples, {} lost) ]",
               opt->out, samples, lost);
  return rc;
}

struct Sample {
  uint64_t ns = 0;
  uint32_t cpu = 0;
  uint32_t pid = 0;
  uint32_t tid = 0;
  uint32_t user = 0;
  std::string comm;
  uint64_t pc = 0;
  std::vector<uint64_t> frames;
};

struct Trace {
  uint32_t hz = 0;
  uint32_t pid = 0;
  uint64_t lost = 0;
  std::vector<Sample> samples;
};

std::optional<Trace> parse_trace(std::string_view text) {
  Trace t;
  size_t i = 0;
  bool header = false;
  while (i < text.size()) {
    size_t start = i;
    while (i < text.size() && text[i] != '\n') {
      i++;
    }
    std::string_view line = text.substr(start, i - start);
    if (i < text.size()) {
      i++;
    }
    if (line.empty()) {
      continue;
    }
    if (line.starts_with("# daveos-perf")) {
      header = true;
      continue;
    }
    if (line.starts_with("hz ")) {
      if (auto v = parse_u64(line.substr(3))) {
        t.hz = static_cast<uint32_t>(*v);
      }
      continue;
    }
    if (line.starts_with("pid ")) {
      if (auto v = parse_u64(line.substr(4))) {
        t.pid = static_cast<uint32_t>(*v);
      }
      continue;
    }
    if (line.starts_with("lost ")) {
      if (auto v = parse_u64(line.substr(5))) {
        t.lost = *v;
      }
      continue;
    }
    if (!line.starts_with("sample ")) {
      continue;
    }
    Sample s;
    std::string_view rest = line.substr(7);
    auto next = [&]() -> std::optional<std::string_view> {
      while (!rest.empty() && rest[0] == ' ') {
        rest.remove_prefix(1);
      }
      if (rest.empty()) {
        return std::nullopt;
      }
      size_t sp = rest.find(' ');
      std::string_view tok =
          sp == std::string_view::npos ? rest : rest.substr(0, sp);
      rest = sp == std::string_view::npos ? std::string_view{}
                                          : rest.substr(sp + 1);
      return tok;
    };
    auto ns = next();
    auto cpu = next();
    auto pid = next();
    auto tid = next();
    auto user = next();
    auto comm = next();
    auto pc = next();
    if (!ns || !cpu || !pid || !tid || !user || !comm || !pc) {
      continue;
    }
    auto nsv = parse_u64(*ns);
    auto cpuv = parse_u64(*cpu);
    auto pidv = parse_u64(*pid);
    auto tidv = parse_u64(*tid);
    auto userv = parse_u64(*user);
    auto pcv = parse_hex(*pc);
    if (!nsv || !cpuv || !pidv || !tidv || !userv || !pcv) {
      continue;
    }
    s.ns = *nsv;
    s.cpu = static_cast<uint32_t>(*cpuv);
    s.pid = static_cast<uint32_t>(*pidv);
    s.tid = static_cast<uint32_t>(*tidv);
    s.user = static_cast<uint32_t>(*userv);
    s.comm = std::string(*comm);
    s.pc = *pcv;
    while (auto fr = next()) {
      if (auto fv = parse_hex(*fr)) {
        s.frames.push_back(*fv);
      }
    }
    t.samples.push_back(std::move(s));
  }
  if (!header) {
    return std::nullopt;
  }
  return t;
}

struct ReportOpt {
  std::string in = "perf.data";
  bool graph = false;
};

std::optional<ReportOpt> parse_report(int argc, char** argv) {
  ReportOpt o;
  for (int i = 0; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-g") {
      o.graph = true;
    } else if (a == "-i" && i + 1 < argc) {
      o.in = argv[++i];
    } else {
      std::println(stderr, "perf: unknown report option {}", a);
      return std::nullopt;
    }
  }
  return o;
}

int cmd_report(int argc, char** argv) {
  auto opt = parse_report(argc, argv);
  if (!opt) {
    usage();
    return 1;
  }
  auto text = read_file(opt->in.c_str());
  if (!text) {
    text = read_file("/proc/perf");
    if (!text) {
      std::println(stderr, "perf: cannot read {}", opt->in);
      return 1;
    }
  }
  auto trace = parse_trace(*text);
  if (!trace) {
    std::println(stderr, "perf: {} is not a daveos-perf trace", opt->in);
    return 1;
  }

  std::map<std::string, uint64_t> by_comm;
  std::map<std::pair<std::string, uint64_t>, uint64_t> by_leaf;
  uint64_t user = 0;
  uint64_t kernel = 0;
  for (const Sample& s : trace->samples) {
    by_comm[s.comm]++;
    by_leaf[{s.comm, s.pc}]++;
    if (s.user != 0) {
      user++;
    } else {
      kernel++;
    }
  }
  uint64_t total = trace->samples.size();
  std::println("# samples: {}  lost: {}  hz: {}", total, trace->lost,
               trace->hz);
  if (total == 0) {
    return 0;
  }
  std::println("# user: {} ({:.1f}%)  kernel: {} ({:.1f}%)", user,
               100.0 * static_cast<double>(user) / static_cast<double>(total),
               kernel,
               100.0 * static_cast<double>(kernel) / static_cast<double>(total));
  std::println("");
  std::println("# Overhead  Samples  Command");
  std::vector<std::pair<std::string, uint64_t>> comms(by_comm.begin(),
                                                      by_comm.end());
  std::sort(comms.begin(), comms.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
  for (const auto& [comm, n] : comms) {
    std::println("  {:7.2f}%  {:7}  {}",
                 100.0 * static_cast<double>(n) / static_cast<double>(total), n,
                 comm);
  }
  std::println("");
  std::println("# Overhead  Samples  Command          Address");
  std::vector<std::pair<std::pair<std::string, uint64_t>, uint64_t>> leaves(
      by_leaf.begin(), by_leaf.end());
  std::sort(leaves.begin(), leaves.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
  size_t shown = 0;
  for (const auto& [key, n] : leaves) {
    std::println("  {:7.2f}%  {:7}  {:<16} {:#x}",
                 100.0 * static_cast<double>(n) / static_cast<double>(total), n,
                 key.first, key.second);
    if (++shown >= 32) {
      break;
    }
  }

  if (opt->graph) {
    std::println("");
    std::println("# call chains");
    size_t limit = total < 16 ? total : 16;
    for (size_t i = 0; i < limit; i++) {
      const Sample& s = trace->samples[i];
      std::println("{} {} {:#x}", s.comm, s.user != 0 ? "user" : "kernel",
                   s.pc);
      for (uint64_t fr : s.frames) {
        std::println("        {:#x}", fr);
      }
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 1;
  }
  std::string_view cmd = argv[1];
  if (cmd == "-h" || cmd == "--help") {
    usage();
    return 0;
  }
  if (cmd == "stat") {
    return cmd_stat(argc - 2, argv + 2);
  }
  if (cmd == "record") {
    return cmd_record(argc - 2, argv + 2);
  }
  if (cmd == "report") {
    return cmd_report(argc - 2, argv + 2);
  }
  usage();
  return 1;
}
