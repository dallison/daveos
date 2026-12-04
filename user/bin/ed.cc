/*
 * /bin/ed — a line editor for scripts.
 *
 *   ed [file]
 *
 * Commands are read from stdin, one per line. Addresses are n, ., $, or a
 * range a,b. a appends after a line, i inserts before, c changes, d deletes,
 * p prints, n numbers, w writes, and q quits. A substitute is literal:
 * s/old/new/ replaces the first match, and s/old/new/g replaces every match.
 * Text for a, i, and c ends at a line that is only ".". q always quits.
 */
#include "line_io.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Ed {
 public:
  static void usage() { std::println(stderr, "usage: ed [file]"); }

  int run(int argc, char** argv) {
    if (argc > 2) {
      usage();
      return 1;
    }
    if (argc == 2) {
      if (std::string_view(argv[1]) == "-h" ||
          std::string_view(argv[1]) == "--help") {
        usage();
        return 0;
      }
      filename_ = argv[1];
      load();
    }
    binutil::LineReader in(0);
    for (;;) {
      auto line = in.next();
      if (!line) {
        std::println(stderr, "ed: read error");
        return 1;
      }
      if (!line->has_value()) {
        break;
      }
      if (!command(**line, &in)) {
        break;
      }
    }
    return errors_ ? 1 : 0;
  }

 private:
  std::vector<std::string> lines_;
  size_t dot_ = 0;
  std::string filename_;
  bool errors_ = false;

  void oops() {
    std::println("?");
    errors_ = true;
  }

  void load() {
    int fd = ::open(filename_.c_str(), O_RDONLY);
    if (fd < 0) {
      return;
    }
    auto lines = binutil::read_all_lines(fd);
    ::close(fd);
    if (!lines) {
      oops();
      return;
    }
    lines_ = std::move(*lines);
    dot_ = lines_.empty() ? 0 : lines_.size();
    size_t bytes = 0;
    for (const std::string& line : lines_) {
      bytes += line.size() + 1;
    }
    std::println("{}", bytes);
  }

  bool command(const std::string& raw, binutil::LineReader* in) {
    std::string_view s = raw;
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
      s.remove_prefix(1);
    }
    bool have_a = false;
    bool have_b = false;
    size_t a = dot_ == 0 ? 0 : dot_;
    size_t b = a;
    if (auto addr = parse_addr(&s); addr.has_value()) {
      a = *addr;
      b = a;
      have_a = true;
      have_b = true;
      if (!s.empty() && s.front() == ',') {
        s.remove_prefix(1);
        auto addr2 = parse_addr(&s);
        if (!addr2) {
          oops();
          return true;
        }
        b = *addr2;
      }
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
      s.remove_prefix(1);
    }
    if (s.empty()) {
      if (!have_a) {
        if (!valid(dot_)) {
          oops();
          return true;
        }
        std::println("{}", lines_[dot_ - 1]);
        return true;
      }
      if (!valid(a)) {
        oops();
        return true;
      }
      dot_ = a;
      std::println("{}", lines_[a - 1]);
      return true;
    }
    char op = s.front();
    s.remove_prefix(1);
    if (op == 'q') {
      return false;
    }
    if (op == '=') {
      std::println("{}", have_a ? a : lines_.size());
      return true;
    }
    if (op == 'a' || op == 'i' || op == 'c') {
      std::vector<std::string> added;
      if (!read_text(in, &added)) {
        return false;
      }
      if (op == 'a') {
        size_t at = have_a ? a : dot_;
        if (at > lines_.size()) {
          oops();
          return true;
        }
        lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(at),
                      added.begin(), added.end());
        dot_ = at + added.size();
        return true;
      }
      if (op == 'i') {
        size_t at = have_a ? a : (dot_ == 0 ? 1 : dot_);
        if (at < 1) {
          at = 1;
        }
        if (at > lines_.size() + 1) {
          oops();
          return true;
        }
        lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(at - 1),
                      added.begin(), added.end());
        dot_ = at - 1 + added.size();
        return true;
      }
      if (!have_a && dot_ == 0 && lines_.empty()) {
        lines_ = std::move(added);
        dot_ = lines_.empty() ? 0 : lines_.size();
        return true;
      }
      if (!range_ok(a, b)) {
        oops();
        return true;
      }
      lines_.erase(lines_.begin() + static_cast<std::ptrdiff_t>(a - 1),
                   lines_.begin() + static_cast<std::ptrdiff_t>(b));
      lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(a - 1),
                    added.begin(), added.end());
      dot_ = a - 1 + added.size();
      if (dot_ == 0 && !lines_.empty()) {
        dot_ = 1;
      }
      if (dot_ > lines_.size()) {
        dot_ = lines_.size();
      }
      return true;
    }
    if (op == 'd') {
      if (!have_a) {
        a = b = dot_;
      }
      if (!range_ok(a, b)) {
        oops();
        return true;
      }
      lines_.erase(lines_.begin() + static_cast<std::ptrdiff_t>(a - 1),
                   lines_.begin() + static_cast<std::ptrdiff_t>(b));
      dot_ = a <= lines_.size() ? a : lines_.size();
      return true;
    }
    if (op == 'p' || op == 'n') {
      if (!have_a) {
        a = b = dot_;
      }
      if (!range_ok(a, b)) {
        oops();
        return true;
      }
      for (size_t i = a; i <= b; i++) {
        if (op == 'n') {
          std::println("{}\t{}", i, lines_[i - 1]);
        } else {
          std::println("{}", lines_[i - 1]);
        }
        dot_ = i;
      }
      return true;
    }
    if (op == 's') {
      if (!have_a) {
        a = b = dot_;
      }
      if (!substitute(s, a, b)) {
        oops();
      }
      return true;
    }
    if (op == 'w') {
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
      }
      if (!s.empty()) {
        filename_ = std::string(s);
      }
      if (filename_.empty()) {
        oops();
        return true;
      }
      size_t from = 1;
      size_t to = lines_.size();
      if (have_a) {
        if (!range_ok(a, b)) {
          oops();
          return true;
        }
        from = a;
        to = b;
      }
      write_file(from, to);
      return true;
    }
    oops();
    return true;
  }

  bool read_text(binutil::LineReader* in, std::vector<std::string>* out) {
    for (;;) {
      auto line = in->next();
      if (!line) {
        oops();
        return false;
      }
      if (!line->has_value() || **line == ".") {
        return true;
      }
      out->push_back(std::move(**line));
    }
  }

  bool substitute(std::string_view s, size_t a, size_t b) {
    if (s.empty() || !range_ok(a, b)) {
      return false;
    }
    char delim = s.front();
    s.remove_prefix(1);
    size_t d1 = s.find(delim);
    if (d1 == std::string_view::npos) {
      return false;
    }
    std::string old(s.substr(0, d1));
    s.remove_prefix(d1 + 1);
    size_t d2 = s.find(delim);
    std::string neu(d2 == std::string_view::npos ? s : s.substr(0, d2));
    bool all = false;
    if (d2 != std::string_view::npos) {
      s.remove_prefix(d2 + 1);
      all = s.find('g') != std::string_view::npos;
    }
    if (old.empty()) {
      return false;
    }
    bool any = false;
    for (size_t i = a; i <= b; i++) {
      std::string& line = lines_[i - 1];
      size_t pos = 0;
      bool hit = false;
      while ((pos = line.find(old, pos)) != std::string::npos) {
        line.replace(pos, old.size(), neu);
        pos += neu.size();
        hit = true;
        any = true;
        if (!all) {
          break;
        }
        if (old.empty()) {
          break;
        }
      }
      if (hit) {
        dot_ = i;
      }
    }
    return any;
  }

  void write_file(size_t from, size_t to) {
    int fd = ::open(filename_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
      oops();
      return;
    }
    size_t bytes = 0;
    for (size_t i = from; i <= to && i <= lines_.size(); i++) {
      if (i == 0) {
        continue;
      }
      std::string line = lines_[i - 1];
      line.push_back('\n');
      if (!binutil::write_all(fd, line)) {
        ::close(fd);
        oops();
        return;
      }
      bytes += line.size();
    }
    ::close(fd);
    std::println("{}", bytes);
  }

  std::optional<size_t> parse_addr(std::string_view* s) const {
    if (s->empty()) {
      return std::nullopt;
    }
    if (s->front() == '.') {
      s->remove_prefix(1);
      return dot_;
    }
    if (s->front() == '$') {
      s->remove_prefix(1);
      return lines_.size();
    }
    if (s->front() < '0' || s->front() > '9') {
      return std::nullopt;
    }
    size_t n = 0;
    while (!s->empty() && s->front() >= '0' && s->front() <= '9') {
      n = n * 10 + static_cast<size_t>(s->front() - '0');
      s->remove_prefix(1);
    }
    return n;
  }

  bool valid(size_t n) const { return n >= 1 && n <= lines_.size(); }

  bool range_ok(size_t a, size_t b) const { return valid(a) && valid(b) && a <= b; }
};

}  // namespace

int main(int argc, char** argv) { return Ed{}.run(argc, argv); }
