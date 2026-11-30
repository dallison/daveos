/*
 * /bin/cut — cut out fields or bytes.
 *
 *   cut -f LIST [-d DELIM] [-s] [file...]
 *   cut -c LIST [file...]
 *   cut -b LIST [file...]
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

class Cut {
 public:
  enum class Mode { Fields, Chars, Bytes };

  struct Options {
    Mode mode = Mode::Fields;
    char delim = '\t';
    bool only_delimited = false;
    std::vector<std::pair<size_t, size_t>> ranges; /* 1-based inclusive */
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: cut -f LIST [-d DELIM] [-s] [file...]");
    std::println(stderr, "       cut -c LIST [file...]");
    std::println(stderr, "       cut -b LIST [file...]");
  }

  static bool parse_list(std::string_view list,
                         std::vector<std::pair<size_t, size_t>>* out) {
    out->clear();
    while (!list.empty()) {
      auto comma = list.find(',');
      std::string_view tok =
          comma == std::string_view::npos ? list : list.substr(0, comma);
      if (comma == std::string_view::npos) {
        list = {};
      } else {
        list.remove_prefix(comma + 1);
      }
      auto dash = tok.find('-');
      if (dash == std::string_view::npos) {
        auto v = binutil::parse_ull(tok);
        if (!v || *v == 0) {
          return false;
        }
        out->push_back({static_cast<size_t>(*v), static_cast<size_t>(*v)});
      } else {
        std::string_view a = tok.substr(0, dash);
        std::string_view b = tok.substr(dash + 1);
        size_t lo = 1;
        size_t hi = static_cast<size_t>(-1);
        if (!a.empty()) {
          auto v = binutil::parse_ull(a);
          if (!v || *v == 0) {
            return false;
          }
          lo = static_cast<size_t>(*v);
        }
        if (!b.empty()) {
          auto v = binutil::parse_ull(b);
          if (!v || *v == 0) {
            return false;
          }
          hi = static_cast<size_t>(*v);
        }
        if (lo > hi) {
          return false;
        }
        out->push_back({lo, hi});
      }
    }
    return !out->empty();
  }

  static bool selected(size_t one_based,
                       const std::vector<std::pair<size_t, size_t>>& ranges) {
    for (auto [lo, hi] : ranges) {
      if (one_based >= lo && one_based <= hi) {
        return true;
      }
    }
    return false;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    bool mode_set = false;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-f" || a == "-c" || a == "-b") {
        if (i + 1 >= argc || !parse_list(argv[++i], &o.ranges)) {
          std::println(stderr, "cut: invalid list");
          return std::nullopt;
        }
        o.mode = (a == "-f") ? Mode::Fields
                             : (a == "-c" ? Mode::Chars : Mode::Bytes);
        mode_set = true;
        continue;
      }
      if (a == "-d") {
        if (i + 1 >= argc || argv[i + 1][0] == '\0') {
          usage();
          return std::nullopt;
        }
        o.delim = argv[++i][0];
        continue;
      }
      if (a == "-s") {
        o.only_delimited = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "cut: invalid option '{}'", a);
        return std::nullopt;
      }
      o.files.push_back(argv[i]);
    }
    if (!mode_set) {
      usage();
      return std::nullopt;
    }
    if (o.files.empty()) {
      o.files.push_back("-");
    }
    return o;
  }

  int run(const Options& opt) const {
    int status = 0;
    for (const char* path : opt.files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "cut: {}: {}", path,
                     binutil::io_err_msg(fd.error()));
        status = 1;
        continue;
      }
      binutil::LineReader r(*fd);
      while (true) {
        auto line = r.next();
        if (!line) {
          status = 1;
          break;
        }
        if (!line->has_value()) {
          break;
        }
        if (!emit(opt, **line)) {
          status = 1;
          break;
        }
      }
      binutil::close_input(*fd);
    }
    return status;
  }

 private:
  static bool emit(const Options& opt, std::string_view line) {
    if (opt.mode == Mode::Fields) {
      if (line.find(opt.delim) == std::string_view::npos) {
        if (opt.only_delimited) {
          return true;
        }
        return binutil::write_line(1, line);
      }
      std::string out;
      size_t field = 0;
      size_t i = 0;
      bool first = true;
      while (i <= line.size()) {
        size_t j = line.find(opt.delim, i);
        if (j == std::string_view::npos) {
          j = line.size();
        }
        field++;
        if (selected(field, opt.ranges)) {
          if (!first) {
            out.push_back(opt.delim);
          }
          out.append(line.substr(i, j - i));
          first = false;
        }
        if (j == line.size()) {
          break;
        }
        i = j + 1;
      }
      return binutil::write_line(1, out);
    }

    /* chars/bytes: 1-based indexes into the line (no newline). */
    std::string out;
    for (size_t i = 0; i < line.size(); i++) {
      if (selected(i + 1, opt.ranges)) {
        out.push_back(line[i]);
      }
    }
    return binutil::write_line(1, out);
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Cut::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Cut{}.run(*opt);
}
