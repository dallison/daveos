/*
 * /bin/od — dump files in octal/hex/decimal.
 *
 *   od [-Ax] [-txz] [-N count] [file...]
 *
 * -t TYPE: o1/o2/o4, x1/x2/x4, d1/d2/d4, c, a  (default o2)
 * -A RADIX: o/d/x/n for address base (default o)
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

class Od {
 public:
  enum class AddrBase { Octal, Decimal, Hex, None };
  enum class Unit { Octal, Hex, Decimal, Char, Named };

  struct Options {
    AddrBase addr = AddrBase::Octal;
    Unit unit = Unit::Octal;
    int width = 2; /* bytes per unit for numeric */
    bool verbose = false;
    long long max_bytes = -1;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: od [-Ax] [-t TYPE] [-N count] [-v] [file...]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-v") {
        o.verbose = true;
        continue;
      }
      if (a.starts_with("-A") && a.size() >= 3) {
        switch (a[2]) {
          case 'o':
            o.addr = AddrBase::Octal;
            break;
          case 'd':
            o.addr = AddrBase::Decimal;
            break;
          case 'x':
            o.addr = AddrBase::Hex;
            break;
          case 'n':
            o.addr = AddrBase::None;
            break;
          default:
            std::println(stderr, "od: invalid -A");
            return std::nullopt;
        }
        continue;
      }
      if (a == "-A") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        std::string_view r = argv[++i];
        if (r == "o") {
          o.addr = AddrBase::Octal;
        } else if (r == "d") {
          o.addr = AddrBase::Decimal;
        } else if (r == "x") {
          o.addr = AddrBase::Hex;
        } else if (r == "n") {
          o.addr = AddrBase::None;
        } else {
          std::println(stderr, "od: invalid -A");
          return std::nullopt;
        }
        continue;
      }
      if (a == "-t" || (a.starts_with("-t") && a.size() > 2)) {
        std::string_view t = a.size() > 2 ? a.substr(2) : argv[++i];
        if (t.empty() || (a == "-t" && i >= argc)) {
          usage();
          return std::nullopt;
        }
        char kind = t[0];
        if (kind == 'c') {
          o.unit = Unit::Char;
          o.width = 1;
        } else if (kind == 'a') {
          o.unit = Unit::Named;
          o.width = 1;
        } else if (kind == 'o' || kind == 'x' || kind == 'd') {
          o.unit = kind == 'o'   ? Unit::Octal
                   : kind == 'x' ? Unit::Hex
                                 : Unit::Decimal;
          o.width = 2;
          if (t.size() >= 2 && t[1] >= '1' && t[1] <= '8') {
            o.width = t[1] - '0';
          }
        } else {
          std::println(stderr, "od: invalid -t");
          return std::nullopt;
        }
        continue;
      }
      if (a == "-N") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v || *v < 0) {
          std::println(stderr, "od: invalid -N");
          return std::nullopt;
        }
        o.max_bytes = *v;
        continue;
      }
      /* Classic shortcuts. */
      if (a == "-x") {
        o.unit = Unit::Hex;
        o.width = 2;
        continue;
      }
      if (a == "-c") {
        o.unit = Unit::Char;
        o.width = 1;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "od: invalid option '{}'", a);
        return std::nullopt;
      }
      o.files.push_back(argv[i]);
    }
    if (o.files.empty()) {
      o.files.push_back("-");
    }
    return o;
  }

  static std::string format_addr(AddrBase b, unsigned long long off) {
    switch (b) {
      case AddrBase::Octal:
        return std::format("{:07o}", off);
      case AddrBase::Decimal:
        return std::format("{:07}", off);
      case AddrBase::Hex:
        return std::format("{:07x}", off);
      case AddrBase::None:
        return "";
    }
    return "";
  }

  static std::string format_unit(const Options& opt, const unsigned char* p,
                                 size_t n) {
    if (opt.unit == Unit::Char || opt.unit == Unit::Named) {
      unsigned char c = p[0];
      if (opt.unit == Unit::Named) {
        static const char* names[33] = {
            "nul", "soh", "stx", "etx", "eot", "enq", "ack", "bel",
            "bs",  "ht",  "nl",  "vt",  "ff",  "cr",  "so",  "si",
            "dle", "dc1", "dc2", "dc3", "dc4", "nak", "syn", "etb",
            "can", "em",  "sub", "esc", "fs",  "gs",  "rs",  "us",
            "sp"};
        if (c < 33) {
          return std::format("{:>3}", names[c]);
        }
        if (c == 127) {
          return "del";
        }
      }
      if (c == '\0') {
        return "  \\0";
      }
      if (c == '\n') {
        return "  \\n";
      }
      if (c == '\r') {
        return "  \\r";
      }
      if (c == '\t') {
        return "  \\t";
      }
      if (std::isprint(c)) {
        return std::format("   {}", static_cast<char>(c));
      }
      return std::format(" {:03o}", c);
    }

    unsigned long long v = 0;
    size_t take = static_cast<size_t>(opt.width);
    if (take > n) {
      take = n;
    }
    for (size_t i = 0; i < take; i++) {
      v |= static_cast<unsigned long long>(p[i]) << (8 * i);
    }
    switch (opt.unit) {
      case Unit::Octal:
        return std::format(" {:0{}o}", v, opt.width * 3);
      case Unit::Hex:
        return std::format(" {:0{}x}", v, opt.width * 2);
      case Unit::Decimal:
        return std::format(" {:{}d}", static_cast<long long>(v),
                           opt.width * 3);
      default:
        return "";
    }
  }

  int run(const Options& opt) const {
    std::string data;
    int status = 0;
    for (const char* path : opt.files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "od: {}: {}", path,
                     binutil::io_err_msg(fd.error()));
        status = 1;
        continue;
      }
      char buf[4096];
      for (;;) {
        if (opt.max_bytes >= 0 &&
            static_cast<long long>(data.size()) >= opt.max_bytes) {
          break;
        }
        size_t want = sizeof(buf);
        if (opt.max_bytes >= 0) {
          long long left = opt.max_bytes - static_cast<long long>(data.size());
          if (left <= 0) {
            break;
          }
          if (static_cast<size_t>(left) < want) {
            want = static_cast<size_t>(left);
          }
        }
        ssize_t n = ::read(*fd, buf, want);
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

    constexpr size_t kLine = 16;
    size_t i = 0;
    std::string prev;
    bool have_prev = false;
    bool starred = false;
    while (i < data.size()) {
      size_t n = std::min(kLine, data.size() - i);
      std::string body;
      size_t j = 0;
      while (j < n) {
        size_t u = static_cast<size_t>(opt.width);
        if (u > n - j) {
          u = n - j;
        }
        body += format_unit(
            opt, reinterpret_cast<const unsigned char*>(data.data() + i + j),
            u);
        j += u;
      }
      if (!opt.verbose && have_prev && body == prev) {
        if (!starred) {
          std::println("*");
          starred = true;
        }
      } else {
        starred = false;
        auto addr = format_addr(opt.addr, i);
        if (addr.empty()) {
          std::println("{}", body);
        } else {
          std::println("{}{}", addr, body);
        }
        prev = body;
        have_prev = true;
      }
      i += n;
    }
    auto end = format_addr(opt.addr, data.size());
    if (!end.empty()) {
      std::println("{}", end);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Od::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Od{}.run(*opt);
}
