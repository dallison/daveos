/*
 * /bin/sort — sort lines of text files.
 *
 *   sort [-nru] [file...]
 */
#include "line_io.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Sort {
 public:
  struct Options {
    bool numeric = false;
    bool reverse = false;
    bool unique = false;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: sort [-nru] [file...]");
  }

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
            case 'n':
              o.numeric = true;
              break;
            case 'r':
              o.reverse = true;
              break;
            case 'u':
              o.unique = true;
              break;
            default:
              std::println(stderr, "sort: invalid option -- '{}'", c);
              return std::nullopt;
          }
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

  static long long num_key(std::string_view s) {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
      i++;
    }
    auto v = binutil::parse_ll(s.substr(i));
    return v.value_or(0);
  }

  int run(const Options& opt) const {
    std::vector<std::string> lines;
    int status = 0;
    for (const char* path : opt.files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "sort: {}: {}", path,
                     binutil::io_err_msg(fd.error()));
        status = 1;
        continue;
      }
      auto got = binutil::read_all_lines(*fd);
      binutil::close_input(*fd);
      if (!got) {
        status = 1;
        continue;
      }
      for (auto& line : *got) {
        lines.push_back(std::move(line));
      }
    }

    if (opt.numeric) {
      std::stable_sort(lines.begin(), lines.end(),
                       [](const std::string& a, const std::string& b) {
                         long long na = num_key(a);
                         long long nb = num_key(b);
                         if (na != nb) {
                           return na < nb;
                         }
                         return a < b;
                       });
    } else {
      std::stable_sort(lines.begin(), lines.end());
    }
    if (opt.reverse) {
      std::reverse(lines.begin(), lines.end());
    }
    if (opt.unique) {
      lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
    }
    for (const auto& line : lines) {
      if (!binutil::write_line(1, line)) {
        return 1;
      }
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Sort::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Sort{}.run(*opt);
}
