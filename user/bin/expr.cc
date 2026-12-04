/*
 * /bin/expr — evaluate an expression given as separate arguments.
 *
 *   expr ARG...
 *
 * Integers use + - * / %. Comparisons are numeric when both sides are
 * integers and lexicographic otherwise. | and & treat 0 and the empty
 * string as false. A result of 0 or empty exits 1.
 */
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Expr {
 public:
  static void usage() { std::println(stderr, "usage: expr ARG..."); }

  int run(int argc, char** argv) const {
    if (argc < 2) {
      usage();
      return 2;
    }
    for (int i = 1; i < argc; i++) {
      if (std::string_view(argv[i]) == "-h" ||
          std::string_view(argv[i]) == "--help") {
        usage();
        return 0;
      }
      tok_.emplace_back(argv[i]);
    }
    std::string result = or_expr();
    if (failed_) {
      return 2;
    }
    if (i_ != tok_.size()) {
      std::println(stderr, "expr: syntax error");
      return 2;
    }
    std::println("{}", result);
    return (result.empty() || result == "0") ? 1 : 0;
  }

 private:
  mutable std::vector<std::string_view> tok_;
  mutable size_t i_ = 0;
  mutable bool failed_ = false;

  bool peek(std::string_view op) const {
    return i_ < tok_.size() && tok_[i_] == op;
  }

  bool take(std::string_view op) const {
    if (!peek(op)) {
      return false;
    }
    i_++;
    return true;
  }

  static bool is_int(std::string_view s, long long* out) {
    if (s.empty()) {
      return false;
    }
    size_t i = 0;
    if (s[0] == '-' || s[0] == '+') {
      if (s.size() == 1) {
        return false;
      }
      i = 1;
    }
    long long v = 0;
    bool neg = s[0] == '-';
    for (; i < s.size(); i++) {
      if (s[i] < '0' || s[i] > '9') {
        return false;
      }
      v = v * 10 + (s[i] - '0');
    }
    *out = neg ? -v : v;
    return true;
  }

  static bool truthy(std::string_view s) { return !s.empty() && s != "0"; }

  std::string or_expr() const {
    std::string left = and_expr();
    while (take("|")) {
      std::string right = and_expr();
      left = truthy(left) ? left : (truthy(right) ? right : "0");
    }
    return left;
  }

  std::string and_expr() const {
    std::string left = cmp_expr();
    while (take("&")) {
      std::string right = cmp_expr();
      left = (truthy(left) && truthy(right)) ? left : "0";
    }
    return left;
  }

  std::string cmp_expr() const {
    std::string left = add_expr();
    while (peek("=") || peek("!=") || peek("<") || peek("<=") || peek(">") ||
           peek(">=")) {
      std::string_view op = tok_[i_++];
      std::string right = add_expr();
      long long a = 0;
      long long b = 0;
      int cmp = 0;
      if (is_int(left, &a) && is_int(right, &b)) {
        cmp = (a > b) - (a < b);
      } else {
        cmp = left.compare(right);
        cmp = (cmp > 0) - (cmp < 0);
      }
      bool ok = false;
      if (op == "=") {
        ok = cmp == 0;
      } else if (op == "!=") {
        ok = cmp != 0;
      } else if (op == "<") {
        ok = cmp < 0;
      } else if (op == "<=") {
        ok = cmp <= 0;
      } else if (op == ">") {
        ok = cmp > 0;
      } else {
        ok = cmp >= 0;
      }
      left = ok ? "1" : "0";
    }
    return left;
  }

  std::string add_expr() const {
    std::string left = mul_expr();
    while (peek("+") || peek("-")) {
      std::string_view op = tok_[i_++];
      std::string right = mul_expr();
      long long a = 0;
      long long b = 0;
      if (!is_int(left, &a) || !is_int(right, &b)) {
        failed_ = true;
        return "0";
      }
      left = std::to_string(op == "+" ? a + b : a - b);
    }
    return left;
  }

  std::string mul_expr() const {
    std::string left = primary();
    while (peek("*") || peek("/") || peek("%")) {
      std::string_view op = tok_[i_++];
      std::string right = primary();
      long long a = 0;
      long long b = 0;
      if (!is_int(left, &a) || !is_int(right, &b)) {
        failed_ = true;
        return "0";
      }
      if ((op == "/" || op == "%") && b == 0) {
        std::println(stderr, "expr: division by zero");
        failed_ = true;
        return "0";
      }
      long long v = 0;
      if (op == "*") {
        v = a * b;
      } else if (op == "/") {
        v = a / b;
      } else {
        v = a % b;
      }
      left = std::to_string(v);
    }
    return left;
  }

  std::string primary() const {
    if (i_ >= tok_.size()) {
      failed_ = true;
      return "0";
    }
    if (take("(")) {
      std::string v = or_expr();
      if (!take(")")) {
        failed_ = true;
      }
      return v;
    }
    return std::string(tok_[i_++]);
  }
};

}  // namespace

int main(int argc, char** argv) { return Expr{}.run(argc, argv); }
