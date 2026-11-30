/*
 * /bin/free — display amount of free and used memory.
 *
 *   free [-h]
 *
 * Reads /proc/meminfo.
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>

namespace {

class Free {
 public:
  struct Options {
    bool human = false;
  };

  static void usage() { std::println(stderr, "usage: free [-h]"); }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help" || a == "--human") {
        if (a == "--help") {
          usage();
          std::exit(0);
        }
        o.human = true;
        continue;
      }
      if (a.starts_with("-")) {
        for (char c : a.substr(1)) {
          if (c == 'h') {
            o.human = true;
          } else {
            std::println(stderr, "free: invalid option -- '{}'", c);
            return std::nullopt;
          }
        }
        continue;
      }
      usage();
      return std::nullopt;
    }
    return o;
  }

  static std::optional<unsigned long long> parse_kb_line(std::string_view line,
                                                         std::string_view key) {
    if (!line.starts_with(key)) {
      return std::nullopt;
    }
    auto colon = line.find(':');
    if (colon == std::string_view::npos) {
      return std::nullopt;
    }
    std::string_view rest = line.substr(colon + 1);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
      rest.remove_prefix(1);
    }
    size_t end = 0;
    while (end < rest.size() && rest[end] >= '0' && rest[end] <= '9') {
      end++;
    }
    return binutil::parse_ull(rest.substr(0, end));
  }

  static std::string fmt(unsigned long long kb, bool human) {
    if (!human) {
      return std::format("{}", kb);
    }
    double v = static_cast<double>(kb);
    const char* u = "K";
    if (v >= 1024) {
      v /= 1024;
      u = "M";
    }
    if (v >= 1024) {
      v /= 1024;
      u = "G";
    }
    if (v >= 10) {
      return std::format("{}{}", static_cast<unsigned long long>(v + 0.5), u);
    }
    return std::format("{:.1f}{}", v, u);
  }

  int run(const Options& opt) const {
    auto fd = binutil::open_input("/proc/meminfo");
    if (!fd) {
      std::println(stderr, "free: cannot read /proc/meminfo");
      return 1;
    }
    unsigned long long total = 0;
    unsigned long long free_kb = 0;
    unsigned long long avail = 0;
    unsigned long long buffers = 0;
    unsigned long long cached = 0;
    binutil::LineReader r(*fd);
    while (true) {
      auto line = r.next();
      if (!line || !line->has_value()) {
        break;
      }
      if (auto v = parse_kb_line(**line, "MemTotal")) {
        total = *v;
      } else if (auto v = parse_kb_line(**line, "MemFree")) {
        free_kb = *v;
      } else if (auto v = parse_kb_line(**line, "MemAvailable")) {
        avail = *v;
      } else if (auto v = parse_kb_line(**line, "Buffers")) {
        buffers = *v;
      } else if (auto v = parse_kb_line(**line, "Cached")) {
        cached = *v;
      }
    }
    binutil::close_input(*fd);
    if (avail == 0) {
      avail = free_kb + buffers + cached;
    }
    unsigned long long used = total > free_kb ? total - free_kb : 0;
    unsigned long long shared = 0;
    std::println("{:<7} {:>10} {:>10} {:>10} {:>10} {:>10}", "", "total",
                 "used", "free", "shared", "available");
    std::println("{:<7} {:>10} {:>10} {:>10} {:>10} {:>10}", "Mem:",
                 fmt(total, opt.human), fmt(used, opt.human),
                 fmt(free_kb, opt.human), fmt(shared, opt.human),
                 fmt(avail, opt.human));
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Free::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Free{}.run(*opt);
}
