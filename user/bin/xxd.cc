/*
 * /bin/xxd — make a hexdump or do the reverse.
 *
 *   xxd [-r] [-p] [-l len] [-s seek] [file]
 */
#include "line_io.h"

#include <unistd.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>

namespace {

class Xxd {
 public:
  struct Options {
    bool reverse = false;
    bool plain = false;
    long long length = -1;
    long long seek = 0;
    const char* file = "-";
  };

  static void usage() {
    std::println(stderr, "usage: xxd [-r] [-p] [-l len] [-s seek] [file]");
  }

  static int hex_val(char c) {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-r") {
        o.reverse = true;
        continue;
      }
      if (a == "-p") {
        o.plain = true;
        continue;
      }
      if (a == "-l") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v || *v < 0) {
          std::println(stderr, "xxd: invalid -l");
          return std::nullopt;
        }
        o.length = *v;
        continue;
      }
      if (a == "-s") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v) {
          std::println(stderr, "xxd: invalid -s");
          return std::nullopt;
        }
        o.seek = *v;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "xxd: invalid option '{}'", a);
        return std::nullopt;
      }
      o.file = argv[i];
    }
    return o;
  }

  int run(const Options& opt) const {
    auto fd = binutil::open_input(opt.file);
    if (!fd) {
      std::println(stderr, "xxd: {}: {}", opt.file,
                   binutil::io_err_msg(fd.error()));
      return 1;
    }
    int status = opt.reverse ? reverse(*fd, opt) : dump(*fd, opt);
    binutil::close_input(*fd);
    return status;
  }

 private:
  static int dump(int fd, const Options& opt) {
    if (opt.seek > 0) {
      char skip[4096];
      long long left = opt.seek;
      while (left > 0) {
        size_t n = left > static_cast<long long>(sizeof(skip))
                       ? sizeof(skip)
                       : static_cast<size_t>(left);
        ssize_t r = ::read(fd, skip, n);
        if (r <= 0) {
          break;
        }
        left -= r;
      }
    }
    std::string data;
    char buf[4096];
    for (;;) {
      if (opt.length >= 0 &&
          static_cast<long long>(data.size()) >= opt.length) {
        break;
      }
      size_t want = sizeof(buf);
      if (opt.length >= 0) {
        long long left = opt.length - static_cast<long long>(data.size());
        if (static_cast<size_t>(left) < want) {
          want = static_cast<size_t>(left);
        }
      }
      ssize_t n = ::read(fd, buf, want);
      if (n < 0) {
        return 1;
      }
      if (n == 0) {
        break;
      }
      data.append(buf, static_cast<size_t>(n));
    }

    if (opt.plain) {
      for (size_t i = 0; i < data.size(); i++) {
        std::print("{:02x}", static_cast<unsigned char>(data[i]));
        if ((i + 1) % 30 == 0) {
          std::println("");
        }
      }
      if (data.size() % 30 != 0) {
        std::println("");
      }
      return 0;
    }

    unsigned long long base = opt.seek > 0 ? static_cast<unsigned long long>(opt.seek)
                                           : 0ull;
    for (size_t off = 0; off < data.size(); off += 16) {
      size_t n = std::min<size_t>(16, data.size() - off);
      std::print("{:08x}: ", base + off);
      for (size_t i = 0; i < 16; i++) {
        if (i < n) {
          std::print("{:02x}", static_cast<unsigned char>(data[off + i]));
        } else {
          std::print("  ");
        }
        if (i % 2 == 1) {
          std::print(" ");
        }
      }
      std::print(" ");
      for (size_t i = 0; i < n; i++) {
        unsigned char c = static_cast<unsigned char>(data[off + i]);
        std::print("{}", std::isprint(c) ? static_cast<char>(c) : '.');
      }
      std::println("");
    }
    return 0;
  }

  static int reverse(int fd, const Options& opt) {
    binutil::LineReader r(fd);
    std::string out;
    while (true) {
      auto line = r.next();
      if (!line) {
        return 1;
      }
      if (!line->has_value()) {
        break;
      }
      std::string_view s = **line;
      if (opt.plain) {
        for (size_t i = 0; i + 1 < s.size();) {
          while (i < s.size() &&
                 (s[i] == ' ' || s[i] == '\t')) {
            i++;
          }
          if (i + 1 >= s.size()) {
            break;
          }
          int hi = hex_val(s[i]);
          int lo = hex_val(s[i + 1]);
          if (hi < 0 || lo < 0) {
            i++;
            continue;
          }
          out.push_back(static_cast<char>((hi << 4) | lo));
          i += 2;
        }
        continue;
      }
      /* Skip address prefix "XXXXXXXX: ". */
      auto colon = s.find(':');
      if (colon != std::string_view::npos) {
        s.remove_prefix(colon + 1);
      }
      auto bar = s.find("  ");
      if (bar != std::string_view::npos) {
        /* Prefer the hex region before ASCII; take first double-space after
         * some hex. */
        size_t hex_end = s.find("  ");
        if (hex_end != std::string_view::npos) {
          s = s.substr(0, hex_end);
        }
      }
      for (size_t i = 0; i + 1 < s.size();) {
        if (s[i] == ' ') {
          i++;
          continue;
        }
        int hi = hex_val(s[i]);
        int lo = hex_val(s[i + 1]);
        if (hi < 0 || lo < 0) {
          break;
        }
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
      }
    }
    if (!binutil::write_all(1, out)) {
      return 1;
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Xxd::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Xxd{}.run(*opt);
}
