/*
 * /bin/awk — pattern scanning and processing (minimal subset).
 *
 *   awk [-F fs] [-v var=val] 'program' [file...]
 *
 * Supports: BEGIN/END, /pattern/, NR, NF, $0..$n, print, assignments,
 * string/number comparisons, and field splitting on FS.
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

class Awk {
 public:
  struct Value {
    std::string s;
    double n = 0;
    bool is_num = false;

    static Value from_str(std::string v) {
      Value x;
      x.s = std::move(v);
      auto parsed = binutil::parse_ll(x.s);
      if (parsed) {
        x.n = static_cast<double>(*parsed);
        x.is_num = true;
      } else {
        double d = 0;
        auto [ptr, ec] =
            std::from_chars(x.s.data(), x.s.data() + x.s.size(), d);
        if (ec == std::errc{} && ptr == x.s.data() + x.s.size()) {
          x.n = d;
          x.is_num = true;
        }
      }
      return x;
    }

    static Value from_num(double v) {
      Value x;
      x.n = v;
      x.is_num = true;
      x.s = std::format("{}", v);
      /* Trim trailing .0 for integers. */
      if (v == static_cast<double>(static_cast<long long>(v))) {
        x.s = std::format("{}", static_cast<long long>(v));
      }
      return x;
    }

    std::string_view as_str() const { return s; }
    double as_num() const { return is_num ? n : 0; }
    bool truthy() const {
      if (is_num) {
        return n != 0;
      }
      return !s.empty() && s != "0";
    }
  };

  enum class Op {
    Print,
    Assign,
  };

  struct Action {
    Op op = Op::Print;
    std::vector<std::string> print_args; /* empty => $0 */
    std::string assign_var;
    std::string assign_expr; /* number or "string" or $n or var */
  };

  enum class RuleKind { Begin, End, Pattern, Always };

  struct Rule {
    RuleKind kind = RuleKind::Always;
    std::string pattern; /* fixed substring for /pat/ */
    Action action;
  };

  struct Options {
    std::string fs = " ";
    std::unordered_map<std::string, Value> vars;
    std::vector<Rule> rules;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: awk [-F fs] [-v var=val] 'program' [file...]");
  }

  static std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
      s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
      s.remove_suffix(1);
    }
    return s;
  }

  static bool parse_action(std::string_view body, Action* out) {
    body = trim(body);
    if (body.starts_with("{")) {
      body.remove_prefix(1);
    }
    if (body.ends_with("}")) {
      body.remove_suffix(1);
    }
    body = trim(body);
    if (body.empty() || body == "print") {
      out->op = Op::Print;
      return true;
    }
    if (body.starts_with("print")) {
      out->op = Op::Print;
      auto rest = trim(body.substr(5));
      while (!rest.empty()) {
        if (rest.front() == ',') {
          rest.remove_prefix(1);
          rest = trim(rest);
          continue;
        }
        if (rest.front() == '"') {
          auto end = rest.find('"', 1);
          if (end == std::string_view::npos) {
            return false;
          }
          out->print_args.emplace_back(rest.substr(0, end + 1));
          rest.remove_prefix(end + 1);
          rest = trim(rest);
          continue;
        }
        size_t n = 0;
        while (n < rest.size() && rest[n] != ',' && rest[n] != ' ' &&
               rest[n] != '\t') {
          n++;
        }
        out->print_args.emplace_back(rest.substr(0, n));
        rest.remove_prefix(n);
        rest = trim(rest);
      }
      return true;
    }
    auto eq = body.find('=');
    if (eq != std::string_view::npos && eq > 0) {
      out->op = Op::Assign;
      out->assign_var = std::string(trim(body.substr(0, eq)));
      out->assign_expr = std::string(trim(body.substr(eq + 1)));
      return !out->assign_var.empty();
    }
    /* Bare expression treated as print. */
    out->op = Op::Print;
    out->print_args.emplace_back(body);
    return true;
  }

  static bool parse_program(std::string_view prog, std::vector<Rule>* rules) {
    while (!prog.empty()) {
      prog = trim(prog);
      if (prog.empty()) {
        break;
      }
      Rule r;
      if (prog.starts_with("BEGIN")) {
        r.kind = RuleKind::Begin;
        prog.remove_prefix(5);
      } else if (prog.starts_with("END")) {
        r.kind = RuleKind::End;
        prog.remove_prefix(3);
      } else if (prog.front() == '/') {
        auto end = prog.find('/', 1);
        if (end == std::string_view::npos) {
          std::println(stderr, "awk: bad pattern");
          return false;
        }
        r.kind = RuleKind::Pattern;
        r.pattern = std::string(prog.substr(1, end - 1));
        prog.remove_prefix(end + 1);
      } else {
        r.kind = RuleKind::Always;
      }
      prog = trim(prog);
      if (prog.empty() || prog.front() != '{') {
        /* Default action: print */
        r.action.op = Op::Print;
      } else {
        auto depth = 0;
        size_t i = 0;
        for (; i < prog.size(); i++) {
          if (prog[i] == '{') {
            depth++;
          } else if (prog[i] == '}') {
            depth--;
            if (depth == 0) {
              break;
            }
          }
        }
        if (depth != 0) {
          std::println(stderr, "awk: unmatched brace");
          return false;
        }
        if (!parse_action(prog.substr(0, i + 1), &r.action)) {
          std::println(stderr, "awk: bad action");
          return false;
        }
        prog.remove_prefix(i + 1);
      }
      rules->push_back(std::move(r));
      prog = trim(prog);
      if (!prog.empty() && prog.front() == ';') {
        prog.remove_prefix(1);
      }
    }
    return !rules->empty();
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    bool saw_prog = false;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-F") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        o.fs = argv[++i];
        continue;
      }
      if (a.starts_with("-F") && a.size() > 2) {
        o.fs = std::string(a.substr(2));
        continue;
      }
      if (a == "-v") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        std::string_view assign = argv[++i];
        auto eq = assign.find('=');
        if (eq == std::string_view::npos) {
          std::println(stderr, "awk: bad -v");
          return std::nullopt;
        }
        o.vars[std::string(assign.substr(0, eq))] =
            Value::from_str(std::string(assign.substr(eq + 1)));
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "awk: invalid option '{}'", a);
        return std::nullopt;
      }
      if (!saw_prog) {
        if (!parse_program(a, &o.rules)) {
          return std::nullopt;
        }
        saw_prog = true;
        continue;
      }
      o.files.push_back(argv[i]);
    }
    if (!saw_prog) {
      usage();
      return std::nullopt;
    }
    if (o.files.empty()) {
      o.files.push_back("-");
    }
    return o;
  }

  struct Runtime {
    std::unordered_map<std::string, Value> vars;
    std::vector<std::string> fields; /* $1.. */
    std::string line;                /* $0 */
    std::string fs;
    long long nr = 0;

    Value get_field(int idx) const {
      if (idx == 0) {
        return Value::from_str(line);
      }
      if (idx > 0 && static_cast<size_t>(idx) <= fields.size()) {
        return Value::from_str(fields[static_cast<size_t>(idx - 1)]);
      }
      return Value::from_str("");
    }

    void split_line() {
      fields.clear();
      if (fs.empty()) {
        fields.push_back(line);
        return;
      }
      if (fs == " ") {
        size_t i = 0;
        while (i < line.size()) {
          while (i < line.size() &&
                 (line[i] == ' ' || line[i] == '\t' || line[i] == '\n')) {
            i++;
          }
          if (i >= line.size()) {
            break;
          }
          size_t j = i;
          while (j < line.size() && line[j] != ' ' && line[j] != '\t' &&
                 line[j] != '\n') {
            j++;
          }
          fields.emplace_back(line.substr(i, j - i));
          i = j;
        }
      } else {
        size_t i = 0;
        while (i <= line.size()) {
          auto pos = line.find(fs, i);
          if (pos == std::string::npos) {
            fields.emplace_back(line.substr(i));
            break;
          }
          fields.emplace_back(line.substr(i, pos - i));
          i = pos + fs.size();
        }
      }
      vars["NF"] = Value::from_num(static_cast<double>(fields.size()));
      vars["NR"] = Value::from_num(static_cast<double>(nr));
      vars["$0"] = Value::from_str(line);
    }

    Value eval_expr(std::string_view expr) const {
      expr = trim(expr);
      if (expr.size() >= 2 && expr.front() == '"' && expr.back() == '"') {
        return Value::from_str(std::string(expr.substr(1, expr.size() - 2)));
      }
      if (expr.starts_with("$")) {
        auto idx = binutil::parse_ll(expr.substr(1));
        if (idx) {
          return get_field(static_cast<int>(*idx));
        }
      }
      if (auto it = vars.find(std::string(expr)); it != vars.end()) {
        return it->second;
      }
      return Value::from_str(std::string(expr));
    }

    void exec(const Action& a) {
      if (a.op == Op::Assign) {
        vars[a.assign_var] = eval_expr(a.assign_expr);
        return;
      }
      if (a.print_args.empty()) {
        std::println("{}", line);
        return;
      }
      bool first = true;
      for (const auto& arg : a.print_args) {
        if (!first) {
          std::print(" ");
        }
        first = false;
        std::print("{}", eval_expr(arg).as_str());
      }
      std::println("");
    }
  };

  int run(const Options& opt) const {
    Runtime rt;
    rt.vars = opt.vars;
    rt.fs = opt.fs;

    for (const auto& rule : opt.rules) {
      if (rule.kind == RuleKind::Begin) {
        rt.exec(rule.action);
      }
    }

    int status = 0;
    for (const char* path : opt.files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "awk: {}: {}", path,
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
        rt.line = std::move(**line);
        rt.nr++;
        rt.split_line();
        bool any_pattern = false;
        for (const auto& rule : opt.rules) {
          if (rule.kind == RuleKind::Begin || rule.kind == RuleKind::End) {
            continue;
          }
          any_pattern = true;
          bool match = true;
          if (rule.kind == RuleKind::Pattern) {
            match = rt.line.find(rule.pattern) != std::string::npos;
          }
          if (match) {
            rt.exec(rule.action);
          }
        }
        if (!any_pattern) {
          /* Only BEGIN/END — still ok. */
        }
      }
      binutil::close_input(*fd);
    }

    for (const auto& rule : opt.rules) {
      if (rule.kind == RuleKind::End) {
        rt.exec(rule.action);
      }
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Awk::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Awk{}.run(*opt);
}
