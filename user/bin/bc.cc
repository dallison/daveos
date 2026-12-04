/*
 * /bin/bc — integer calculator.
 *
 *   bc [-e expr]
 *
 * Arithmetic is 64-bit and truncating: there is no scale. Operators are
 * + - * / % and ^, with variables and assignment. Each expression prints
 * its value. ^ is an integer power (a negative exponent is an error, and
 * 0^0 is 1). quit ends the program. With -e, stdin is not read.
 */
#include "line_io.h"

#include <print>
#include <string>
#include <utility>
#include <vector>

namespace {

enum class Kind {
  End,
  Num,
  Name,
  Plus,
  Minus,
  Star,
  Slash,
  Percent,
  Caret,
  Equal,
  LParen,
  RParen,
  Semi
};

struct Tok {
  Kind kind = Kind::End;
  std::string text;
  long long num = 0;
};

class Bc {
 public:
  static void usage() { std::println(stderr, "usage: bc [-e expr]"); }

  int run(int argc, char** argv) const {
    std::string source;
    bool from_expr = false;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a == "-e") {
        if (i + 1 >= argc) {
          usage();
          return 1;
        }
        if (from_expr) {
          source.push_back('\n');
        }
        source += argv[++i];
        from_expr = true;
        continue;
      }
      usage();
      return 1;
    }
    if (!from_expr) {
      binutil::LineReader in(0);
      for (;;) {
        auto line = in.next();
        if (!line) {
          std::println(stderr, "bc: read error");
          return 1;
        }
        if (!line->has_value()) {
          break;
        }
        source += **line;
        source.push_back('\n');
      }
    }
    if (!tokenize(source)) {
      return 1;
    }
    return eval();
  }

 private:
  mutable std::vector<Tok> tok_;
  mutable size_t i_ = 0;
  mutable bool failed_ = false;
  mutable std::vector<std::pair<std::string, long long>> vars_;

  bool tokenize(const std::string& source) const {
    for (size_t i = 0; i < source.size();) {
      char c = source[i];
      if (c == ' ' || c == '\t' || c == '\r') {
        i++;
        continue;
      }
      if (c == '#') {
        while (i < source.size() && source[i] != '\n') {
          i++;
        }
        continue;
      }
      if (c == '\n' || c == ';') {
        push(Kind::Semi);
        i++;
        continue;
      }
      if (c >= '0' && c <= '9') {
        long long v = 0;
        while (i < source.size() && source[i] >= '0' && source[i] <= '9') {
          v = v * 10 + (source[i] - '0');
          i++;
        }
        Tok t;
        t.kind = Kind::Num;
        t.num = v;
        tok_.push_back(std::move(t));
        continue;
      }
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
        size_t start = i;
        i++;
        while (i < source.size()) {
          char d = source[i];
          if ((d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z') ||
              (d >= '0' && d <= '9') || d == '_') {
            i++;
            continue;
          }
          break;
        }
        Tok t;
        t.kind = Kind::Name;
        t.text = source.substr(start, i - start);
        tok_.push_back(std::move(t));
        continue;
      }
      Kind k = Kind::End;
      if (c == '+') {
        k = Kind::Plus;
      } else if (c == '-') {
        k = Kind::Minus;
      } else if (c == '*') {
        k = Kind::Star;
      } else if (c == '/') {
        k = Kind::Slash;
      } else if (c == '%') {
        k = Kind::Percent;
      } else if (c == '^') {
        k = Kind::Caret;
      } else if (c == '=') {
        k = Kind::Equal;
      } else if (c == '(') {
        k = Kind::LParen;
      } else if (c == ')') {
        k = Kind::RParen;
      } else {
        std::println(stderr, "bc: invalid character '{}'", c);
        return false;
      }
      push(k);
      i++;
    }
    push(Kind::End);
    return true;
  }

  void push(Kind k) const {
    Tok t;
    t.kind = k;
    tok_.push_back(std::move(t));
  }

  bool is(Kind k) const { return tok_[i_].kind == k; }

  bool take(Kind k) const {
    if (!is(k)) {
      return false;
    }
    i_++;
    return true;
  }

  long long* find(const std::string& name) const {
    for (auto& e : vars_) {
      if (e.first == name) {
        return &e.second;
      }
    }
    return nullptr;
  }

  long long get(const std::string& name) const {
    if (long long* v = find(name); v != nullptr) {
      return *v;
    }
    return 0;
  }

  void set(const std::string& name, long long v) const {
    if (long long* cur = find(name); cur != nullptr) {
      *cur = v;
      return;
    }
    vars_.emplace_back(name, v);
  }

  int eval() const {
    while (!is(Kind::End)) {
      while (take(Kind::Semi)) {
      }
      if (is(Kind::End)) {
        break;
      }
      if (is(Kind::Name) && tok_[i_].text == "quit" &&
          (tok_[i_ + 1].kind == Kind::Semi || tok_[i_ + 1].kind == Kind::End)) {
        break;
      }
      long long v = parse_expr();
      if (failed_) {
        return 1;
      }
      std::println("{}", v);
      if (is(Kind::End)) {
        break;
      }
      if (!take(Kind::Semi)) {
        std::println(stderr, "bc: syntax error");
        return 1;
      }
    }
    return 0;
  }

  long long parse_expr() const {
    if (is(Kind::Name) && tok_[i_ + 1].kind == Kind::Equal) {
      std::string name = tok_[i_].text;
      i_ += 2;
      long long v = parse_expr();
      if (!failed_) {
        set(name, v);
      }
      return v;
    }
    return parse_add();
  }

  long long parse_add() const {
    long long v = parse_mul();
    while (!failed_ && (is(Kind::Plus) || is(Kind::Minus))) {
      Kind op = tok_[i_++].kind;
      long long r = parse_mul();
      v = op == Kind::Plus ? v + r : v - r;
    }
    return v;
  }

  long long parse_mul() const {
    long long v = parse_pow();
    while (!failed_ &&
           (is(Kind::Star) || is(Kind::Slash) || is(Kind::Percent))) {
      Kind op = tok_[i_++].kind;
      long long r = parse_pow();
      if (op == Kind::Star) {
        v *= r;
        continue;
      }
      if (r == 0) {
        std::println(stderr, "bc: division by zero");
        failed_ = true;
        return 0;
      }
      v = op == Kind::Slash ? v / r : v % r;
    }
    return v;
  }

  long long parse_pow() const {
    long long v = parse_unary();
    if (failed_ || !take(Kind::Caret)) {
      return v;
    }
    long long e = parse_pow();
    if (failed_) {
      return 0;
    }
    if (e < 0) {
      std::println(stderr, "bc: negative exponent");
      failed_ = true;
      return 0;
    }
    long long r = 1;
    while (e > 0) {
      if ((e & 1) != 0) {
        r *= v;
      }
      v *= v;
      e >>= 1;
    }
    return r;
  }

  long long parse_unary() const {
    if (take(Kind::Minus)) {
      return -parse_unary();
    }
    if (take(Kind::Plus)) {
      return parse_unary();
    }
    return parse_primary();
  }

  long long parse_primary() const {
    if (take(Kind::LParen)) {
      long long v = parse_expr();
      if (!take(Kind::RParen)) {
        std::println(stderr, "bc: syntax error");
        failed_ = true;
      }
      return v;
    }
    if (is(Kind::Num)) {
      return tok_[i_++].num;
    }
    if (is(Kind::Name)) {
      return get(tok_[i_++].text);
    }
    std::println(stderr, "bc: syntax error");
    failed_ = true;
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Bc{}.run(argc, argv); }
