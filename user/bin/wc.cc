/*
 * /bin/wc — count lines, words, and bytes.
 *
 *   wc [-clw] [file...]
 */
#include "line_io.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Wc {
 public:
  struct Options {
    bool lines = false;
    bool words = false;
    bool bytes = false;
    std::vector<const char*> files;
  };

  struct Counts {
    unsigned long long lines = 0;
    unsigned long long words = 0;
    unsigned long long bytes = 0;
  };

  static void usage() { std::println(stderr, "usage: wc [-clw] [file...]"); }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a.starts_with("-") && a != "-") {
        for (char c : a.substr(1)) {
          switch (c) {
            case 'l':
              o.lines = true;
              break;
            case 'w':
              o.words = true;
              break;
            case 'c':
              o.bytes = true;
              break;
            default:
              std::println(stderr, "wc: invalid option -- '{}'", c);
              usage();
              return std::nullopt;
          }
        }
        continue;
      }
      o.files.push_back(argv[i]);
    }
    if (!o.lines && !o.words && !o.bytes) {
      o.lines = o.words = o.bytes = true;
    }
    if (o.files.empty()) {
      o.files.push_back("-");
    }
    return o;
  }

  int run(const Options& opt) const {
    Counts total{};
    int status = 0;
    const bool multi = opt.files.size() > 1;
    for (const char* path : opt.files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "wc: {}: {}", path, binutil::io_err_msg(fd.error()));
        status = 1;
        continue;
      }
      Counts c = count_fd(*fd);
      binutil::close_input(*fd);
      print_counts(opt, c, path);
      total.lines += c.lines;
      total.words += c.words;
      total.bytes += c.bytes;
    }
    if (multi) {
      print_counts(opt, total, "total");
    }
    return status;
  }

 private:
  static Counts count_fd(int fd) {
    Counts c{};
    bool in_word = false;
    char buf[4096];
    for (;;) {
      ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n < 0) {
        break;
      }
      if (n == 0) {
        break;
      }
      c.bytes += static_cast<unsigned long long>(n);
      for (ssize_t i = 0; i < n; i++) {
        unsigned char ch = static_cast<unsigned char>(buf[i]);
        if (ch == '\n') {
          c.lines++;
        }
        if (std::isspace(ch)) {
          in_word = false;
        } else if (!in_word) {
          in_word = true;
          c.words++;
        }
      }
    }
    return c;
  }

  static void print_counts(const Options& opt, const Counts& c,
                           const char* path) {
    if (opt.lines) {
      std::print("{:8}", c.lines);
    }
    if (opt.words) {
      std::print("{:8}", c.words);
    }
    if (opt.bytes) {
      std::print("{:8}", c.bytes);
    }
    if (std::strcmp(path, "-") != 0) {
      std::print(" {}", path);
    }
    std::println();
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Wc::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Wc{}.run(*opt);
}
