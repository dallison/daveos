/*
 * /bin/dd — convert and copy a file.
 *
 *   dd [if=FILE] [of=FILE] [bs=N] [count=N] [skip=N] [seek=N] [status=none]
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

class Dd {
 public:
  struct Options {
    const char* in_path = nullptr;
    const char* out_path = nullptr;
    size_t bs = 512;
    long long count = -1;
    long long skip = 0;
    long long seek = 0;
    bool quiet = false;
  };

  static void usage() {
    std::println(stderr,
                 "usage: dd [if=FILE] [of=FILE] [bs=N] [count=N] [skip=N] "
                 "[seek=N] [status=none]");
  }

  static std::optional<unsigned long long> parse_size(std::string_view s) {
    if (s.empty()) {
      return std::nullopt;
    }
    unsigned long long mul = 1;
    char last = s.back();
    if (last == 'k' || last == 'K') {
      mul = 1024;
      s.remove_suffix(1);
    } else if (last == 'M') {
      mul = 1024ull * 1024;
      s.remove_suffix(1);
    } else if (last == 'G') {
      mul = 1024ull * 1024 * 1024;
      s.remove_suffix(1);
    } else if (last == 'b') {
      mul = 512;
      s.remove_suffix(1);
    }
    auto v = binutil::parse_ull(s);
    if (!v) {
      return std::nullopt;
    }
    return *v * mul;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      auto eq = a.find('=');
      if (eq == std::string_view::npos) {
        std::println(stderr, "dd: invalid argument '{}'", a);
        return std::nullopt;
      }
      std::string_view key = a.substr(0, eq);
      std::string_view val = a.substr(eq + 1);
      if (key == "if") {
        o.in_path = argv[i] + eq + 1;
      } else if (key == "of") {
        o.out_path = argv[i] + eq + 1;
      } else if (key == "bs") {
        auto v = parse_size(val);
        if (!v || *v == 0) {
          std::println(stderr, "dd: invalid bs");
          return std::nullopt;
        }
        o.bs = static_cast<size_t>(*v);
      } else if (key == "count") {
        auto v = binutil::parse_ll(val);
        if (!v || *v < 0) {
          std::println(stderr, "dd: invalid count");
          return std::nullopt;
        }
        o.count = *v;
      } else if (key == "skip") {
        auto v = binutil::parse_ll(val);
        if (!v || *v < 0) {
          std::println(stderr, "dd: invalid skip");
          return std::nullopt;
        }
        o.skip = *v;
      } else if (key == "seek") {
        auto v = binutil::parse_ll(val);
        if (!v || *v < 0) {
          std::println(stderr, "dd: invalid seek");
          return std::nullopt;
        }
        o.seek = *v;
      } else if (key == "status") {
        o.quiet = (val == "none");
      } else {
        std::println(stderr, "dd: unknown operand '{}'", key);
        return std::nullopt;
      }
    }
    return o;
  }

  int run(const Options& opt) const {
    int in_fd = 0;
    int out_fd = 1;
    if (opt.in_path != nullptr) {
      in_fd = open(opt.in_path, O_RDONLY);
      if (in_fd < 0) {
        std::println(stderr, "dd: cannot open '{}'", opt.in_path);
        return 1;
      }
    }
    if (opt.out_path != nullptr) {
      out_fd = open(opt.out_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (out_fd < 0) {
        std::println(stderr, "dd: cannot open '{}'", opt.out_path);
        if (in_fd > 0) {
          close(in_fd);
        }
        return 1;
      }
    }

    std::string buf(opt.bs, '\0');
    auto discard = [&](long long blocks) -> bool {
      for (long long i = 0; i < blocks; i++) {
        ssize_t n = ::read(in_fd, buf.data(), opt.bs);
        if (n < 0) {
          return false;
        }
        if (n == 0) {
          break;
        }
      }
      return true;
    };
    if (opt.skip > 0 && !discard(opt.skip)) {
      std::println(stderr, "dd: skip failed");
      return 1;
    }
    if (opt.seek > 0 && out_fd > 0) {
      /* Write zeros to advance; no lseek guarantee on all fds. */
      std::string zeros(opt.bs, '\0');
      for (long long i = 0; i < opt.seek; i++) {
        if (!binutil::write_all(out_fd, zeros)) {
          std::println(stderr, "dd: seek failed");
          return 1;
        }
      }
    }

    unsigned long long records_in = 0;
    unsigned long long records_out = 0;
    unsigned long long bytes = 0;
    for (;;) {
      if (opt.count >= 0 &&
          static_cast<long long>(records_in) >= opt.count) {
        break;
      }
      ssize_t n = ::read(in_fd, buf.data(), opt.bs);
      if (n < 0) {
        std::println(stderr, "dd: read error");
        return 1;
      }
      if (n == 0) {
        break;
      }
      records_in++;
      if (!binutil::write_all(out_fd,
                              std::string_view(buf.data(), static_cast<size_t>(n)))) {
        std::println(stderr, "dd: write error");
        return 1;
      }
      records_out++;
      bytes += static_cast<unsigned long long>(n);
    }

    if (in_fd > 0) {
      close(in_fd);
    }
    if (out_fd > 1) {
      close(out_fd);
    }
    if (!opt.quiet) {
      std::println("{}+0 records in", records_in);
      std::println("{}+0 records out", records_out);
      std::println("{} bytes copied", bytes);
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Dd::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Dd{}.run(*opt);
}
