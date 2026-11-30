/*
 * /bin/hexdump — ASCII/hex dump of files.
 *
 *   hexdump [-Cv] [file...]
 *
 * -C: canonical hex+ASCII (default)
 * -v: do not suppress duplicate lines
 */
#include "line_io.h"

#include <unistd.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Hexdump {
 public:
  struct Options {
    bool verbose = false;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: hexdump [-Cv] [file...]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-C" || a == "-v") {
        if (a == "-v") {
          o.verbose = true;
        }
        continue;
      }
      if (a.starts_with("-") && a != "-") {
        for (char c : a.substr(1)) {
          if (c == 'C') {
            continue;
          }
          if (c == 'v') {
            o.verbose = true;
            continue;
          }
          std::println(stderr, "hexdump: invalid option -- '{}'", c);
          return std::nullopt;
        }
        continue;
      }
      o.files.push_back(argv[i]);
    }
    if (o.files.empty()) {
      o.files.push_back("-");
    }
    return o;
  }

  int run(const Options& opt) const {
    std::string data;
    int status = 0;
    for (const char* path : opt.files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "hexdump: {}: {}", path,
                     binutil::io_err_msg(fd.error()));
        status = 1;
        continue;
      }
      char buf[4096];
      for (;;) {
        ssize_t n = ::read(*fd, buf, sizeof(buf));
        if (n < 0) {
          status = 1;
          break;
        }
        if (n == 0) {
          break;
        }
        data.append(buf, static_cast<size_t>(n));
      }
      binutil::close_input(*fd);
    }

    std::string prev;
    bool have_prev = false;
    bool starred = false;
    for (size_t off = 0; off < data.size(); off += 16) {
      size_t n = std::min<size_t>(16, data.size() - off);
      std::string hex;
      std::string ascii;
      for (size_t i = 0; i < 16; i++) {
        if (i == 8) {
          hex.push_back(' ');
        }
        if (i < n) {
          unsigned char c =
              static_cast<unsigned char>(data[off + i]);
          hex += std::format(" {:02x}", c);
          ascii.push_back(std::isprint(c) ? static_cast<char>(c) : '.');
        } else {
          hex += "   ";
          ascii.push_back(' ');
        }
      }
      std::string line = std::format("{:08x} {}  |{}|", off, hex, ascii);
      if (!opt.verbose && have_prev && hex == prev) {
        if (!starred) {
          std::println("*");
          starred = true;
        }
      } else {
        starred = false;
        std::println("{}", line);
        prev = hex;
        have_prev = true;
      }
    }
    std::println("{:08x}", data.size());
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Hexdump::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Hexdump{}.run(*opt);
}
