/*
 * /bin/sleep — pause for a number of seconds (fractional ok).
 *
 *   sleep NUMBER[s|m|h|d]...
 */
#include <poll.h>
#include <unistd.h>

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string_view>

namespace {

class Sleep {
 public:
  static void usage() {
    std::println(stderr, "usage: sleep NUMBER[smhd]...");
  }

  /* Parse one operand into milliseconds. */
  static std::optional<long long> parse_ms(std::string_view s) {
    if (s.empty()) {
      return std::nullopt;
    }
    char unit = 's';
    char last = s.back();
    if (last == 's' || last == 'm' || last == 'h' || last == 'd') {
      unit = last;
      s.remove_suffix(1);
    }
    if (s.empty()) {
      return std::nullopt;
    }
    double v = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size() || v < 0) {
      return std::nullopt;
    }
    double scale = 1.0;
    switch (unit) {
      case 'm':
        scale = 60.0;
        break;
      case 'h':
        scale = 3600.0;
        break;
      case 'd':
        scale = 86400.0;
        break;
      default:
        break;
    }
    return static_cast<long long>(v * scale * 1000.0 + 0.5);
  }

  int run(int argc, char** argv) const {
    if (argc < 2) {
      usage();
      return 1;
    }
    long long total_ms = 0;
    for (int i = 1; i < argc; i++) {
      if (std::strcmp(argv[i], "-h") == 0 ||
          std::strcmp(argv[i], "--help") == 0) {
        usage();
        return 0;
      }
      auto ms = parse_ms(argv[i]);
      if (!ms) {
        std::println(stderr, "sleep: invalid time interval '{}'", argv[i]);
        return 1;
      }
      total_ms += *ms;
    }
    while (total_ms > 0) {
      int chunk = total_ms > 60000 ? 60000 : static_cast<int>(total_ms);
      (void)::poll(nullptr, 0, chunk);
      total_ms -= chunk;
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Sleep{}.run(argc, argv); }
