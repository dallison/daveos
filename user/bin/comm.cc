/*
 * /bin/comm — compare two sorted files line by line.
 *
 *   comm [-123] file1 file2
 *
 * Column 1 is only in file1, column 2 is only in file2, and column 3 is
 * in both. -1, -2, and -3 suppress those columns.
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>

namespace {

class Comm {
 public:
  static void usage() { std::println(stderr, "usage: comm [-123] file1 file2"); }

  int run(int argc, char** argv) const {
    bool show[3] = {true, true, true};
    const char* files[2] = {nullptr, nullptr};
    int nfiles = 0;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a.starts_with("-") && a.size() > 1) {
        for (char c : a.substr(1)) {
          if (c < '1' || c > '3') {
            usage();
            return 1;
          }
          show[c - '1'] = false;
        }
        continue;
      }
      if (nfiles == 2) {
        usage();
        return 1;
      }
      files[nfiles++] = argv[i];
    }
    if (nfiles != 2) {
      usage();
      return 1;
    }
    auto a = binutil::open_input(files[0]);
    auto b = binutil::open_input(files[1]);
    if (!a || !b) {
      std::println(stderr, "comm: cannot open input");
      return 1;
    }
    binutil::LineReader ra(*a);
    binutil::LineReader rb(*b);
    std::optional<std::string> la;
    std::optional<std::string> lb;
    if (!pull(ra, &la) || !pull(rb, &lb)) {
      return 1;
    }
    while (la.has_value() || lb.has_value()) {
      int col = 0;
      std::string text;
      if (!la.has_value()) {
        col = 1;
        text = *lb;
        if (!pull(rb, &lb)) {
          return 1;
        }
      } else if (!lb.has_value()) {
        col = 0;
        text = *la;
        if (!pull(ra, &la)) {
          return 1;
        }
      } else if (*la == *lb) {
        col = 2;
        text = *la;
        if (!pull(ra, &la) || !pull(rb, &lb)) {
          return 1;
        }
      } else if (*la < *lb) {
        col = 0;
        text = *la;
        if (!pull(ra, &la)) {
          return 1;
        }
      } else {
        col = 1;
        text = *lb;
        if (!pull(rb, &lb)) {
          return 1;
        }
      }
      if (!show[col]) {
        continue;
      }
      std::string prefix;
      for (int i = 0; i < col; i++) {
        if (show[i]) {
          prefix.push_back('\t');
        }
      }
      if (!binutil::write_line(1, prefix + text)) {
        return 1;
      }
    }
    binutil::close_input(*a);
    binutil::close_input(*b);
    return 0;
  }

 private:
  static bool pull(binutil::LineReader& r, std::optional<std::string>* line) {
    auto n = r.next();
    if (!n) {
      std::println(stderr, "comm: read error");
      return false;
    }
    *line = std::move(*n);
    return true;
  }
};

}  // namespace

int main(int argc, char** argv) { return Comm{}.run(argc, argv); }
