/*
 * /bin/kstat — kernel performance statistics.
 *
 *   kstat [-d] [-i seconds] [-n count] [-r]
 *
 * Reads /proc/kstat: context switches with average and max switch time,
 * priority preemptions, live thread and process counts, interrupts, page
 * faults with average and max fault time, ext4 cache hits/misses, PMU
 * cache/TLB refills, syscall average and max time, and block I/O accounting.
 *
 *   -d          print deltas (and per-second rates with -i)
 *   -i seconds  repeat every N seconds
 *   -n count    stop after COUNT samples
 *   -r          write "reset" to /proc/kstat before sampling
 */
#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <charconv>
#include <cstdint>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

constinit std::string_view kProcPath = "/proc/kstat";
constexpr uint64_t kMaxInterval = 86400;
constexpr std::string_view kResetCmd = "reset\n";

struct CloseFd {
  void operator()(int* fd) const noexcept {
    if (fd == nullptr) {
      return;
    }
    if (*fd >= 0) {
      ::close(*fd);
    }
    delete fd;
  }
};

using UniqueFd = std::unique_ptr<int, CloseFd>;

[[nodiscard]] UniqueFd open_fd(std::string_view path, int flags) {
  std::string name(path);
  int fd = ::open(name.c_str(), flags);
  if (fd < 0) {
    return nullptr;
  }
  return UniqueFd(new int(fd));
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

[[nodiscard]] constexpr uint64_t delta(uint64_t now, uint64_t prev) {
  return now >= prev ? now - prev : 0;
}

[[nodiscard]] constexpr double rate(uint64_t d, double secs) {
  return secs > 0.0 ? static_cast<double>(d) / secs : 0.0;
}

struct IrqRow {
  unsigned irq = 0;
  std::string name;
  uint64_t count = 0;
};

struct CpuRow {
  unsigned index = 0;
  uint64_t user = 0;
  uint64_t system = 0;
  uint64_t idle = 0;
  uint64_t ctxt = 0;
  uint64_t irq = 0;
  uint64_t preempt = 0;
  uint64_t pmu_cycles = 0;
  uint64_t pmu_l1d_refill = 0;
};

class Snap {
 public:
  uint64_t uptime_ns = 0;
  uint64_t cpus = 0;
  uint64_t user_ticks = 0;
  uint64_t system_ticks = 0;
  uint64_t idle_ticks = 0;
  uint64_t ctxt = 0;
  uint64_t preempt = 0;
  uint64_t threads = 0;
  uint64_t processes = 0;
  uint64_t ctxt_ns = 0;
  uint64_t ctxt_timed = 0;
  uint64_t ctxt_max_ns = 0;
  uint64_t irq_total = 0;
  uint64_t ipi = 0;
  uint64_t spurious = 0;
  uint64_t syscall_count = 0;
  uint64_t syscall_ns = 0;
  uint64_t syscall_max_ns = 0;
  uint64_t fault_count = 0;
  uint64_t fault_ns = 0;
  uint64_t fault_max_ns = 0;
  uint64_t tlb_shootdowns = 0;
  uint64_t blk_reqs = 0;
  uint64_t blk_bytes = 0;
  uint64_t blk_wait_ns = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  uint64_t pmu = 0;
  uint64_t pmu_cycles = 0;
  uint64_t pmu_inst = 0;
  uint64_t pmu_l1d_refill = 0;
  uint64_t pmu_l2d_refill = 0;
  uint64_t pmu_tlb_refill = 0;
  std::vector<CpuRow> cpu;
  std::vector<IrqRow> irqs;

  struct Field {
    std::string_view key;
    uint64_t Snap::* member;
  };

  static constexpr std::array<Field, 33> kFields{{
      {"uptime_ns", &Snap::uptime_ns},
      {"cpus", &Snap::cpus},
      {"user_ticks", &Snap::user_ticks},
      {"system_ticks", &Snap::system_ticks},
      {"idle_ticks", &Snap::idle_ticks},
      {"ctxt", &Snap::ctxt},
      {"preempt", &Snap::preempt},
      {"threads", &Snap::threads},
      {"processes", &Snap::processes},
      {"ctxt_ns", &Snap::ctxt_ns},
      {"ctxt_timed", &Snap::ctxt_timed},
      {"ctxt_max_ns", &Snap::ctxt_max_ns},
      {"irq_total", &Snap::irq_total},
      {"ipi", &Snap::ipi},
      {"spurious", &Snap::spurious},
      {"syscall_count", &Snap::syscall_count},
      {"syscall_ns", &Snap::syscall_ns},
      {"syscall_max_ns", &Snap::syscall_max_ns},
      {"fault_count", &Snap::fault_count},
      {"fault_ns", &Snap::fault_ns},
      {"fault_max_ns", &Snap::fault_max_ns},
      {"tlb_shootdowns", &Snap::tlb_shootdowns},
      {"blk_reqs", &Snap::blk_reqs},
      {"blk_bytes", &Snap::blk_bytes},
      {"blk_wait_ns", &Snap::blk_wait_ns},
      {"cache_hits", &Snap::cache_hits},
      {"cache_misses", &Snap::cache_misses},
      {"pmu", &Snap::pmu},
      {"pmu_cycles", &Snap::pmu_cycles},
      {"pmu_inst", &Snap::pmu_inst},
      {"pmu_l1d_refill", &Snap::pmu_l1d_refill},
      {"pmu_l2d_refill", &Snap::pmu_l2d_refill},
      {"pmu_tlb_refill", &Snap::pmu_tlb_refill},
  }};

  [[nodiscard]] static std::expected<Snap, std::string> parse(
      std::string_view text) {
    Snap out;
    size_t pos = 0;
    while (pos < text.size()) {
      size_t nl = text.find('\n', pos);
      std::string_view line = nl == std::string_view::npos
                                  ? text.substr(pos)
                                  : text.substr(pos, nl - pos);
      pos = nl == std::string_view::npos ? text.size() : nl + 1;
      if (line.empty() || line.front() == '#') {
        continue;
      }
      if (line.starts_with("cpu") && line.size() > 3 && line[3] >= '0' &&
          line[3] <= '9') {
        auto row = parse_cpu_line(line);
        if (!row) {
          return std::unexpected(std::string(row.error()));
        }
        out.cpu.push_back(std::move(*row));
        continue;
      }
      if (line.starts_with("irq ")) {
        auto row = parse_irq_line(line);
        if (!row) {
          return std::unexpected(std::string(row.error()));
        }
        out.irqs.push_back(std::move(*row));
        continue;
      }
      auto sp = line.find(' ');
      if (sp == std::string_view::npos) {
        return std::unexpected("missing value");
      }
      auto value = parse_u64(line.substr(sp + 1));
      if (!value) {
        return std::unexpected("bad integer");
      }
      std::string_view key = line.substr(0, sp);
      if (key == "irq_cpu") {
        continue;
      }
      if (!out.set_field(key, *value)) {
        return std::unexpected("unknown key");
      }
    }
    return out;
  }

  [[nodiscard]] const CpuRow* find_cpu(unsigned index) const {
    for (const CpuRow& row : cpu) {
      if (row.index == index) {
        return &row;
      }
    }
    return nullptr;
  }

  [[nodiscard]] uint64_t irq_count(unsigned irq) const {
    for (const IrqRow& row : irqs) {
      if (row.irq == irq) {
        return row.count;
      }
    }
    return 0;
  }

 private:
  [[nodiscard]] bool set_field(std::string_view key, uint64_t value) {
    for (const Field& field : kFields) {
      if (field.key == key) {
        this->*field.member = value;
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] static std::expected<CpuRow, std::string> parse_cpu_line(
      std::string_view line) {
    CpuRow row;
    size_t i = 3;
    unsigned idx = 0;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
      idx = idx * 10u + static_cast<unsigned>(line[i] - '0');
      i++;
    }
    row.index = idx;
    auto take = [&](std::string_view key, uint64_t* dst) -> bool {
      while (i < line.size() && line[i] == ' ') {
        i++;
      }
      if (!line.substr(i).starts_with(key)) {
        return false;
      }
      i += key.size();
      while (i < line.size() && line[i] == ' ') {
        i++;
      }
      size_t start = i;
      while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
        i++;
      }
      auto v = parse_u64(line.substr(start, i - start));
      if (!v) {
        return false;
      }
      *dst = *v;
      return true;
    };
    if (!take("user", &row.user) || !take("system", &row.system) ||
        !take("idle", &row.idle) || !take("ctxt", &row.ctxt) ||
        !take("irq", &row.irq) || !take("preempt", &row.preempt) ||
        !take("pmu_cycles", &row.pmu_cycles) ||
        !take("pmu_l1d_refill", &row.pmu_l1d_refill)) {
      return std::unexpected("bad cpu line");
    }
    return row;
  }

  [[nodiscard]] static std::expected<IrqRow, std::string> parse_irq_line(
      std::string_view line) {
    IrqRow row;
    std::string_view rest = line.substr(4);
    auto sp1 = rest.find(' ');
    if (sp1 == std::string_view::npos) {
      return std::unexpected("bad irq line");
    }
    auto irq = parse_u64(rest.substr(0, sp1));
    if (!irq) {
      return std::unexpected("bad irq number");
    }
    rest = rest.substr(sp1 + 1);
    while (!rest.empty() && rest.front() == ' ') {
      rest.remove_prefix(1);
    }
    auto sp2 = rest.find(' ');
    if (sp2 == std::string_view::npos) {
      return std::unexpected("bad irq line");
    }
    row.irq = static_cast<unsigned>(*irq);
    row.name = std::string(rest.substr(0, sp2));
    rest = rest.substr(sp2 + 1);
    while (!rest.empty() && rest.front() == ' ') {
      rest.remove_prefix(1);
    }
    auto count = parse_u64(rest);
    if (!count) {
      return std::unexpected("bad irq count");
    }
    row.count = *count;
    return row;
  }
};

class KstatFile {
 public:
  [[nodiscard]] static std::expected<std::string, std::string> read() {
    UniqueFd fd = open_fd(kProcPath, O_RDONLY);
    if (!fd) {
      return std::unexpected("cannot read /proc/kstat");
    }
    std::string out;
    /* /proc/kstat is reformatted on every read; stop after a short read. */
    std::array<char, 8192> buf{};
    for (;;) {
      ssize_t n = ::read(*fd, buf.data(), buf.size());
      if (n < 0) {
        return std::unexpected("cannot read /proc/kstat");
      }
      if (n == 0) {
        break;
      }
      out.append(buf.data(), static_cast<size_t>(n));
      if (static_cast<size_t>(n) < buf.size()) {
        break;
      }
    }
    return out;
  }

  [[nodiscard]] static std::expected<void, std::string> reset() {
    UniqueFd fd = open_fd(kProcPath, O_WRONLY);
    if (!fd) {
      return std::unexpected("cannot open /proc/kstat for reset");
    }
    ssize_t n = ::write(*fd, kResetCmd.data(), kResetCmd.size());
    if (n != static_cast<ssize_t>(kResetCmd.size())) {
      return std::unexpected("reset failed");
    }
    return {};
  }

  [[nodiscard]] static std::expected<Snap, std::string> load() {
    auto text = read();
    if (!text) {
      return std::unexpected(text.error());
    }
    auto snap = Snap::parse(*text);
    if (!snap) {
      return std::unexpected("cannot parse /proc/kstat");
    }
    return snap;
  }
};

class Kstat {
 public:
  struct Options {
    bool deltas = false;
    bool reset = false;
    unsigned interval = 0;
    unsigned count = 0;
  };

  static void usage() {
    std::println(stderr, "usage: kstat [-d] [-i seconds] [-n count] [-r]");
  }

  [[nodiscard]] static std::optional<Options> parse(std::span<char*> args) {
    Options o;
    for (size_t i = 1; i < args.size(); i++) {
      std::string_view a = args[i];
      if (a == "-h" || a == "--help") {
        usage();
        return std::nullopt;
      }
      if (a == "-d") {
        o.deltas = true;
        continue;
      }
      if (a == "-r") {
        o.reset = true;
        continue;
      }
      if (a == "-i" || a == "-n") {
        if (i + 1 >= args.size()) {
          usage();
          return std::nullopt;
        }
        auto v = parse_u64(args[++i]);
        if (!v || *v == 0 || *v > kMaxInterval) {
          usage();
          return std::nullopt;
        }
        if (a == "-i") {
          o.interval = static_cast<unsigned>(*v);
        } else {
          o.count = static_cast<unsigned>(*v);
        }
        continue;
      }
      usage();
      return std::nullopt;
    }
    return o;
  }

  explicit Kstat(Options opt) : opt_(opt) {}

  [[nodiscard]] int run() {
    if (opt_.reset) {
      if (auto st = KstatFile::reset(); !st) {
        std::println(stderr, "kstat: {}", st.error());
        return 1;
      }
    }

    std::unique_ptr<Snap> prev;
    unsigned samples = 0;
    for (;;) {
      auto cur = KstatFile::load();
      if (!cur) {
        std::println(stderr, "kstat: {}", cur.error());
        return 1;
      }
      if (samples > 0) {
        std::println("");
      }
      print(*cur, prev.get(), opt_.deltas && prev != nullptr, opt_.interval);
      prev = std::make_unique<Snap>(std::move(*cur));
      samples++;
      if (opt_.interval == 0) {
        break;
      }
      if (opt_.count != 0 && samples >= opt_.count) {
        break;
      }
      ::sleep(opt_.interval);
    }
    return 0;
  }

 private:
  Options opt_;

  static void print_kv(std::string_view name, uint64_t v, bool deltas,
                       double secs) {
    if (deltas && secs > 0.0) {
      std::println("  {:<22} {:>12}  {:>10.1f}/s", name, v, rate(v, secs));
    } else {
      std::println("  {:<22} {:>12}", name, v);
    }
  }

  static void print(const Snap& s, const Snap* prev, bool deltas,
                    double interval) {
    double secs = 0.0;
    if (prev != nullptr && s.uptime_ns > prev->uptime_ns) {
      secs = static_cast<double>(s.uptime_ns - prev->uptime_ns) / 1e9;
    } else if (interval > 0.0) {
      secs = interval;
    }

    auto val = [&](uint64_t now, uint64_t old) {
      return (deltas && prev != nullptr) ? delta(now, old) : now;
    };

    double up = static_cast<double>(s.uptime_ns) / 1e9;
    std::println("DaveOS kernel stats  up {:.3f}s  {} cpu{}  {} processes  {} threads",
                 up, s.cpus, s.cpus == 1 ? "" : "s", s.processes, s.threads);
    std::println("{:<6} {:>10} {:>10} {:>10} {:>10} {:>10} {:>10}", "cpu",
                 "user", "sys", "idle", "ctxt", "irq", "preempt");

    uint64_t user = val(s.user_ticks, prev != nullptr ? prev->user_ticks : 0);
    uint64_t sys =
        val(s.system_ticks, prev != nullptr ? prev->system_ticks : 0);
    uint64_t idle = val(s.idle_ticks, prev != nullptr ? prev->idle_ticks : 0);
    uint64_t ctxt = val(s.ctxt, prev != nullptr ? prev->ctxt : 0);
    uint64_t irq = val(s.irq_total, prev != nullptr ? prev->irq_total : 0);
    uint64_t preempt = val(s.preempt, prev != nullptr ? prev->preempt : 0);
    std::println("{:<6} {:10} {:10} {:10} {:10} {:10} {:10}", "all", user, sys,
                 idle, ctxt, irq, preempt);
    for (const CpuRow& c : s.cpu) {
      const CpuRow* p = prev != nullptr ? prev->find_cpu(c.index) : nullptr;
      std::println("{:<6} {:10} {:10} {:10} {:10} {:10} {:10}",
                   std::format("cpu{}", c.index),
                   val(c.user, p != nullptr ? p->user : 0),
                   val(c.system, p != nullptr ? p->system : 0),
                   val(c.idle, p != nullptr ? p->idle : 0),
                   val(c.ctxt, p != nullptr ? p->ctxt : 0),
                   val(c.irq, p != nullptr ? p->irq : 0),
                   val(c.preempt, p != nullptr ? p->preempt : 0));
    }

    std::println("events{}", deltas ? " (delta)" : "");
    print_kv("processes", s.processes, false, 0.0);
    print_kv("threads", s.threads, false, 0.0);
    print_kv("context switches", ctxt, deltas, secs);
    print_kv("preemptions", preempt, deltas, secs);
    uint64_t ctxt_ns = val(s.ctxt_ns, prev != nullptr ? prev->ctxt_ns : 0);
    uint64_t ctxt_timed =
        val(s.ctxt_timed, prev != nullptr ? prev->ctxt_timed : 0);
    print_kv("ctxt_ns", ctxt_ns, deltas, secs);
    uint64_t ctxt_avg_ns = ctxt_timed == 0 ? 0 : ctxt_ns / ctxt_timed;
    std::println("  {:<22} {:>12}", "ctxt_avg_ns", ctxt_avg_ns);
    std::println("  {:<22} {:>12}", "ctxt_max_ns", s.ctxt_max_ns);
    print_kv("interrupts", irq, deltas, secs);
    print_kv("ipi", val(s.ipi, prev != nullptr ? prev->ipi : 0), deltas, secs);
    print_kv("spurious irq",
             val(s.spurious, prev != nullptr ? prev->spurious : 0), deltas,
             secs);
    uint64_t syscalls =
        val(s.syscall_count, prev != nullptr ? prev->syscall_count : 0);
    uint64_t syscall_ns =
        val(s.syscall_ns, prev != nullptr ? prev->syscall_ns : 0);
    print_kv("syscalls", syscalls, deltas, secs);
    print_kv("syscall_ns", syscall_ns, deltas, secs);
    uint64_t syscall_avg_ns = syscalls == 0 ? 0 : syscall_ns / syscalls;
    std::println("  {:<22} {:>12}", "syscall_avg_ns", syscall_avg_ns);
    std::println("  {:<22} {:>12}", "syscall_max_ns", s.syscall_max_ns);
    uint64_t faults =
        val(s.fault_count, prev != nullptr ? prev->fault_count : 0);
    uint64_t fault_ns = val(s.fault_ns, prev != nullptr ? prev->fault_ns : 0);
    print_kv("page faults", faults, deltas, secs);
    print_kv("fault_ns", fault_ns, deltas, secs);
    uint64_t fault_avg_ns = faults == 0 ? 0 : fault_ns / faults;
    std::println("  {:<22} {:>12}", "fault_avg_ns", fault_avg_ns);
    std::println("  {:<22} {:>12}", "fault_max_ns", s.fault_max_ns);
    print_kv("tlb shootdowns",
             val(s.tlb_shootdowns, prev != nullptr ? prev->tlb_shootdowns : 0),
             deltas, secs);

    uint64_t hits = val(s.cache_hits, prev != nullptr ? prev->cache_hits : 0);
    uint64_t misses =
        val(s.cache_misses, prev != nullptr ? prev->cache_misses : 0);
    uint64_t lookups = hits + misses;
    double hitpct = lookups == 0 ? 0.0
                                 : 100.0 * static_cast<double>(hits) /
                                       static_cast<double>(lookups);
    std::println("  {:<22} {:>12}  misses {:>8}  hit {:.1f}%",
                 "ext4 cache hits", hits, misses, hitpct);

    if (s.pmu != 0) {
      print_kv("pmu cycles",
               val(s.pmu_cycles, prev != nullptr ? prev->pmu_cycles : 0),
               deltas, secs);
      print_kv("pmu instructions",
               val(s.pmu_inst, prev != nullptr ? prev->pmu_inst : 0), deltas,
               secs);
      print_kv("l1d cache refill",
               val(s.pmu_l1d_refill, prev != nullptr ? prev->pmu_l1d_refill : 0),
               deltas, secs);
      print_kv("l2d cache refill",
               val(s.pmu_l2d_refill, prev != nullptr ? prev->pmu_l2d_refill : 0),
               deltas, secs);
      print_kv("l1d tlb refill",
               val(s.pmu_tlb_refill, prev != nullptr ? prev->pmu_tlb_refill : 0),
               deltas, secs);
    } else {
      std::println("  pmu                    unavailable");
    }

    std::println("block io");
    print_kv("requests", val(s.blk_reqs, prev != nullptr ? prev->blk_reqs : 0),
             deltas, secs);
    print_kv("bytes", val(s.blk_bytes, prev != nullptr ? prev->blk_bytes : 0),
             deltas, secs);
    print_kv("wait_ns",
             val(s.blk_wait_ns, prev != nullptr ? prev->blk_wait_ns : 0),
             deltas, secs);

    if (!s.irqs.empty()) {
      std::println("interrupts");
      std::println("  {:>4}  {:<16} {:>12}", "irq", "name", "count");
      for (const IrqRow& r : s.irqs) {
        uint64_t old = prev != nullptr ? prev->irq_count(r.irq) : 0;
        uint64_t c =
            (deltas && prev != nullptr) ? delta(r.count, old) : r.count;
        if (deltas && prev != nullptr && c == 0) {
          continue;
        }
        std::println("  {:4}  {:<16} {:12}", r.irq, r.name, c);
      }
    }
  }
};

}  // namespace

int main(int argc, char** argv) {
  std::span<char*> args(argv, static_cast<size_t>(argc));
  for (size_t i = 1; i < args.size(); i++) {
    std::string_view a = args[i];
    if (a == "-h" || a == "--help") {
      Kstat::usage();
      return 0;
    }
  }
  auto opt = Kstat::parse(args);
  if (!opt) {
    return 1;
  }
  return Kstat(*opt).run();
}
