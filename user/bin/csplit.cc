/*
 * /bin/csplit — split a file on line numbers or regular expressions.
 *
 *   csplit [-f prefix] [-n digits] file spec...
 *
 * A line number or /regex/ starts the next piece: the current piece is
 * everything up to, but not including, that line. {n} repeats the previous
 * pattern n more times. Each piece is written to prefixNN and its size is
 * printed. The default prefix is "xx".
 */
#include "line_io.h"

#include <fcntl.h>
#include <regex.h>
#include <unistd.h>

#include <cstdlib>
#include <print>
#include <string>
#include <utility>
#include <vector>

namespace {

struct Spec {
  bool regex = false;
  long long line = 0;
  std::string pattern;
};

class Csplit {
 public:
  static void usage() {
    std::println(stderr, "usage: csplit [-f prefix] [-n digits] file spec...");
  }

  int run(int argc, char** argv) const {
    std::string prefix = "xx";
    int width = 2;
    const char* path = nullptr;
    std::vector<std::string_view> specs;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a == "-f") {
        if (i + 1 >= argc) {
          usage();
          return 1;
        }
        prefix = argv[++i];
        continue;
      }
      if (a == "-n") {
        if (i + 1 >= argc) {
          usage();
          return 1;
        }
        auto n = binutil::parse_ll(argv[++i]);
        if (!n || *n < 1 || *n > 8) {
          std::println(stderr, "csplit: bad width");
          return 1;
        }
        width = static_cast<int>(*n);
        continue;
      }
      if (a.starts_with("-") && a != "-") {
        usage();
        return 1;
      }
      if (path == nullptr) {
        path = argv[i];
      } else {
        specs.emplace_back(argv[i]);
      }
    }
    if (path == nullptr || specs.empty()) {
      usage();
      return 1;
    }
    std::vector<Spec> parsed;
    if (!parse_specs(specs, &parsed)) {
      return 1;
    }
    auto fd = binutil::open_input(path);
    if (!fd) {
      std::println(stderr, "csplit: cannot open {}", path);
      return 1;
    }
    auto lines = binutil::read_all_lines(*fd);
    binutil::close_input(*fd);
    if (!lines) {
      std::println(stderr, "csplit: read error");
      return 1;
    }
    std::vector<std::pair<size_t, size_t>> pieces;
    size_t from = 0;
    bool prev_regex = false;
    for (const Spec& spec : parsed) {
      size_t at = 0;
      if (!locate(*lines, spec, from, prev_regex, &at)) {
        std::println(stderr, "csplit: {} out of range",
                     spec.regex ? spec.pattern : std::to_string(spec.line));
        return 1;
      }
      pieces.emplace_back(from, at);
      from = at;
      prev_regex = spec.regex;
    }
    pieces.emplace_back(from, lines->size());
    for (size_t i = 0; i < pieces.size(); i++) {
      std::string name = prefix + pad(i, width);
      size_t bytes = 0;
      if (!write_piece(name, *lines, pieces[i].first, pieces[i].second, &bytes)) {
        return 1;
      }
      std::println("{}", bytes);
    }
    return 0;
  }

 private:
  static bool parse_specs(const std::vector<std::string_view>& raw,
                          std::vector<Spec>* out) {
    for (std::string_view s : raw) {
      if (s.size() >= 3 && s.front() == '{' && s.back() == '}') {
        auto n = binutil::parse_ll(s.substr(1, s.size() - 2));
        if (!n || *n < 0 || out->empty() || !out->back().regex) {
          std::println(stderr, "csplit: bad repeat");
          return false;
        }
        Spec again = out->back();
        for (long long i = 0; i < *n; i++) {
          out->push_back(again);
        }
        continue;
      }
      if (s.size() >= 2 && s.front() == '/' && s.back() == '/') {
        Spec spec;
        spec.regex = true;
        spec.pattern = std::string(s.substr(1, s.size() - 2));
        out->push_back(std::move(spec));
        continue;
      }
      auto n = binutil::parse_ll(s);
      if (!n || *n < 1) {
        std::println(stderr, "csplit: bad spec '{}'", s);
        return false;
      }
      Spec spec;
      spec.line = *n;
      out->push_back(spec);
    }
    return true;
  }

  static bool match_line(const std::string& pattern, const std::string& line) {
    regex_t re;
    if (regcomp(&re, pattern.c_str(), REG_EXTENDED) != 0) {
      return false;
    }
    int rc = regexec(&re, line.c_str(), 0, nullptr, 0);
    regfree(&re);
    return rc == 0;
  }

  static bool locate(const std::vector<std::string>& lines, const Spec& spec,
                     size_t from, bool prev_regex, size_t* at) {
    if (!spec.regex) {
      size_t index = static_cast<size_t>(spec.line - 1);
      if (index <= from || index > lines.size()) {
        return false;
      }
      *at = index;
      return true;
    }
    size_t start = from;
    if (prev_regex && start < lines.size()) {
      start++;
    }
    for (size_t i = start; i < lines.size(); i++) {
      if (match_line(spec.pattern, lines[i])) {
        *at = i;
        return true;
      }
    }
    return false;
  }

  static std::string pad(size_t n, int width) {
    std::string s = std::to_string(n);
    if (static_cast<int>(s.size()) < width) {
      s.insert(0, static_cast<size_t>(width) - s.size(), '0');
    }
    return s;
  }

  static bool write_piece(const std::string& name,
                          const std::vector<std::string>& lines, size_t begin,
                          size_t end, size_t* bytes) {
    int fd = ::open(name.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
      std::println(stderr, "csplit: cannot create {}", name);
      return false;
    }
    size_t n = 0;
    for (size_t i = begin; i < end; i++) {
      std::string line = lines[i];
      line.push_back('\n');
      if (!binutil::write_all(fd, line)) {
        ::close(fd);
        return false;
      }
      n += line.size();
    }
    ::close(fd);
    *bytes = n;
    return true;
  }
};

}  // namespace

int main(int argc, char** argv) { return Csplit{}.run(argc, argv); }
