/*
 * /bin/uniq — report or omit repeated lines.
 *
 *   uniq [-cdu] [input [output]]
 */
#include "line_io.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>

namespace {

class Uniq {
 public:
  struct Options {
    bool count = false;
    bool repeated = false;
    bool unique = false;
    const char* in = "-";
    const char* out = nullptr;
  };

  static void usage() {
    std::println(stderr, "usage: uniq [-cdu] [input [output]]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    int file_i = 0;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a.starts_with("-") && a != "-") {
        for (char c : a.substr(1)) {
          switch (c) {
            case 'c':
              o.count = true;
              break;
            case 'd':
              o.repeated = true;
              break;
            case 'u':
              o.unique = true;
              break;
            default:
              std::println(stderr, "uniq: invalid option -- '{}'", c);
              return std::nullopt;
          }
        }
        continue;
      }
      if (file_i == 0) {
        o.in = argv[i];
      } else if (file_i == 1) {
        o.out = argv[i];
      } else {
        usage();
        return std::nullopt;
      }
      file_i++;
    }
    return o;
  }

  int run(const Options& opt) const {
    auto infd = binutil::open_input(opt.in);
    if (!infd) {
      std::println(stderr, "uniq: {}: {}", opt.in,
                   binutil::io_err_msg(infd.error()));
      return 1;
    }
    int outfd = 1;
    if (opt.out != nullptr) {
      outfd = open(opt.out, O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (outfd < 0) {
        std::println(stderr, "uniq: cannot open '{}'", opt.out);
        binutil::close_input(*infd);
        return 1;
      }
    }

    binutil::LineReader r(*infd);
    std::string prev;
    bool have = false;
    unsigned long long n = 0;
    auto flush = [&](std::string_view line, unsigned long long count) -> bool {
      if (opt.repeated && count < 2) {
        return true;
      }
      if (opt.unique && count != 1) {
        return true;
      }
      if (opt.count) {
        auto s = std::format("{:7} {}", count, line);
        return binutil::write_line(outfd, s);
      }
      return binutil::write_line(outfd, line);
    };

    int status = 0;
    while (true) {
      auto line = r.next();
      if (!line) {
        status = 1;
        break;
      }
      if (!line->has_value()) {
        if (have && !flush(prev, n)) {
          status = 1;
        }
        break;
      }
      if (!have) {
        prev = std::move(**line);
        have = true;
        n = 1;
        continue;
      }
      if (**line == prev) {
        n++;
        continue;
      }
      if (!flush(prev, n)) {
        status = 1;
        break;
      }
      prev = std::move(**line);
      n = 1;
    }

    binutil::close_input(*infd);
    if (outfd != 1) {
      close(outfd);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Uniq::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Uniq{}.run(*opt);
}
