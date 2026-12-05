/*
 * /bin/make — build the first target, or the targets named on the command line.
 *
 *   make [-f file] [-n] [-s] [name=value ...] [target ...]
 *
 * Recipes may start with a tab or spaces. VAR = value, $(VAR), ${VAR}, and $V
 * expand to a command-line assignment, a makefile value, the environment, or a
 * built-in default (CC=cc, CXX=c++, AS=as). Automatic variables $@ $< $^ $* are
 * set for each recipe. A target is skipped when its file exists and is strictly
 * newer than every dependency. .PHONY marks a name that is always rebuilt.
 *
 * When no explicit rule exists, built-in suffix rules build .o from .c / .cc /
 * .cpp / .C / .s / .S if the matching source file is present.
 * -n prints the commands; -s stays quiet.
 */
#include "line_io.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <print>
#include <string>
#include <utility>
#include <vector>

namespace {

struct Rule {
  std::string target;
  std::vector<std::string> deps;
  std::vector<std::string> cmds;
  bool phony = false;
};

class Make {
 public:
  static void usage() {
    std::println(stderr,
                 "usage: make [-f file] [-n] [-s] [name=value ...] [target ...]");
  }

  int run(int argc, char** argv) {
    const char* file = nullptr;
    std::vector<std::string> goals;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a.starts_with("-") && a.size() > 1 &&
          a.find('=') == std::string_view::npos) {
        for (char c : a.substr(1)) {
          if (c == 'n') {
            dry_ = true;
          } else if (c == 's') {
            silent_ = true;
          } else if (c == 'f') {
            if (i + 1 >= argc) {
              usage();
              return 1;
            }
            file = argv[++i];
          } else {
            usage();
            return 1;
          }
        }
        continue;
      }
      std::string arg = argv[i];
      if (size_t eq = arg.find('='); eq != std::string::npos && eq > 0) {
        cmd_vars_.emplace_back(arg.substr(0, eq), arg.substr(eq + 1));
      } else {
        goals.push_back(arg);
      }
    }
    if (!load(file)) {
      return 1;
    }
    mark_phony();
    if (goals.empty()) {
      for (const Rule& rule : rules_) {
        if (rule.target.empty() || rule.target[0] == '.') {
          continue;
        }
        goals.push_back(rule.target);
        break;
      }
    }
    if (goals.empty()) {
      std::println(stderr, "make: no targets");
      return 1;
    }
    for (const std::string& goal : goals) {
      int status = build(goal);
      if (status != 0) {
        return status;
      }
    }
    return 0;
  }

 private:
  std::vector<Rule> rules_;
  std::vector<std::pair<std::string, std::string>> file_vars_;
  std::vector<std::pair<std::string, std::string>> cmd_vars_;
  std::vector<std::pair<std::string, std::string>> auto_vars_;
  std::vector<std::string> done_;
  std::vector<std::string> working_;
  bool dry_ = false;
  bool silent_ = false;

  static bool contains(const std::vector<std::string>& v, const std::string& s) {
    for (const std::string& e : v) {
      if (e == s) {
        return true;
      }
    }
    return false;
  }

  Rule* find_rule(const std::string& name) {
    for (Rule& rule : rules_) {
      if (rule.target == name) {
        return &rule;
      }
    }
    return nullptr;
  }

  static const char* builtin_var(const std::string& name) {
    if (name == "CC") {
      return "cc";
    }
    if (name == "CXX") {
      return "c++";
    }
    if (name == "AS") {
      return "as";
    }
    if (name == "CFLAGS" || name == "CXXFLAGS" || name == "CPPFLAGS" ||
        name == "ASFLAGS" || name == "LDFLAGS") {
      return "";
    }
    return nullptr;
  }

  const std::string* lookup_raw(const std::string& name) const {
    for (size_t i = auto_vars_.size(); i > 0; i--) {
      if (auto_vars_[i - 1].first == name) {
        return &auto_vars_[i - 1].second;
      }
    }
    for (size_t i = cmd_vars_.size(); i > 0; i--) {
      if (cmd_vars_[i - 1].first == name) {
        return &cmd_vars_[i - 1].second;
      }
    }
    for (size_t i = file_vars_.size(); i > 0; i--) {
      if (file_vars_[i - 1].first == name) {
        return &file_vars_[i - 1].second;
      }
    }
    return nullptr;
  }

  std::string expand(std::string_view in, int depth) const {
    if (depth > 16) {
      return std::string(in);
    }
    std::string out;
    for (size_t i = 0; i < in.size(); i++) {
      if (in[i] != '$' || i + 1 >= in.size()) {
        out.push_back(in[i]);
        continue;
      }
      if (in[i + 1] == '$') {
        out.push_back('$');
        i++;
        continue;
      }
      std::string name;
      if (in[i + 1] == '(' || in[i + 1] == '{') {
        char end = in[i + 1] == '(' ? ')' : '}';
        i += 2;
        size_t start = i;
        while (i < in.size() && in[i] != end) {
          i++;
        }
        name = std::string(in.substr(start, i - start));
      } else {
        name = std::string(1, in[++i]);
      }
      if (const std::string* raw = lookup_raw(name); raw != nullptr) {
        out += expand(*raw, depth + 1);
      } else if (const char* env = std::getenv(name.c_str()); env != nullptr) {
        out += env;
      } else if (const char* builtin = builtin_var(name); builtin != nullptr) {
        out += builtin;
      }
    }
    return out;
  }

  static std::string strip_comment(std::string_view line) {
    bool esc = false;
    for (size_t i = 0; i < line.size(); i++) {
      if (esc) {
        esc = false;
        continue;
      }
      if (line[i] == '\\') {
        esc = true;
        continue;
      }
      if (line[i] == '#') {
        return std::string(line.substr(0, i));
      }
    }
    return std::string(line);
  }

  static void split_ws(std::string_view s, std::vector<std::string>* out) {
    size_t i = 0;
    while (i < s.size()) {
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        i++;
      }
      if (i >= s.size()) {
        break;
      }
      size_t start = i;
      while (i < s.size() && s[i] != ' ' && s[i] != '\t') {
        i++;
      }
      out->emplace_back(s.substr(start, i - start));
    }
  }

  bool load(const char* file) {
    int fd = -1;
    if (file != nullptr) {
      fd = ::open(file, O_RDONLY);
      if (fd < 0) {
        std::println(stderr, "make: cannot open {}", file);
        return false;
      }
    } else {
      fd = ::open("Makefile", O_RDONLY);
      if (fd < 0) {
        fd = ::open("makefile", O_RDONLY);
      }
      if (fd < 0) {
        std::println(stderr, "make: no makefile");
        return false;
      }
    }
    auto lines = binutil::read_all_lines(fd);
    ::close(fd);
    if (!lines) {
      std::println(stderr, "make: read error");
      return false;
    }
    size_t recipe_at = static_cast<size_t>(-1);
    for (const std::string& raw : *lines) {
      bool recipe = !raw.empty() && (raw[0] == ' ' || raw[0] == '\t');
      if (recipe) {
        if (recipe_at >= rules_.size()) {
          std::println(stderr, "make: recipe outside a rule");
          return false;
        }
        std::string cmd = raw;
        size_t i = 0;
        while (i < cmd.size() && (cmd[i] == ' ' || cmd[i] == '\t')) {
          i++;
        }
        cmd.erase(0, i);
        if (!cmd.empty()) {
          for (size_t r = recipe_at; r < rules_.size(); r++) {
            rules_[r].cmds.push_back(cmd);
          }
        }
        continue;
      }
      recipe_at = static_cast<size_t>(-1);
      std::string line = strip_comment(raw);
      size_t b = 0;
      while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) {
        b++;
      }
      size_t e = line.size();
      while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t')) {
        e--;
      }
      line = line.substr(b, e - b);
      if (line.empty()) {
        continue;
      }
      size_t colon = line.find(':');
      size_t eq = line.find('=');
      if (eq != std::string::npos && (colon == std::string::npos || eq < colon)) {
        std::string name = line.substr(0, eq);
        std::string value = line.substr(eq + 1);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
          name.pop_back();
        }
        while (!value.empty() &&
               (value.front() == ' ' || value.front() == '\t')) {
          value.erase(value.begin());
        }
        if (name.empty()) {
          std::println(stderr, "make: bad assignment");
          return false;
        }
        file_vars_.emplace_back(std::move(name), std::move(value));
        continue;
      }
      if (colon == std::string::npos) {
        std::println(stderr, "make: bad line '{}'", line);
        return false;
      }
      std::string left = expand(line.substr(0, colon), 0);
      std::string right = expand(line.substr(colon + 1), 0);
      std::vector<std::string> targets;
      split_ws(left, &targets);
      if (targets.empty()) {
        std::println(stderr, "make: missing target");
        return false;
      }
      std::vector<std::string> deps;
      split_ws(right, &deps);
      recipe_at = rules_.size();
      for (const std::string& target : targets) {
        Rule rule;
        rule.target = target;
        rule.deps = deps;
        rules_.push_back(std::move(rule));
      }
    }
    return true;
  }

  void mark_phony() {
    for (const Rule& rule : rules_) {
      if (rule.target != ".PHONY") {
        continue;
      }
      for (const std::string& dep : rule.deps) {
        if (Rule* r = find_rule(dep); r != nullptr) {
          r->phony = true;
        }
      }
    }
  }

  static bool stamp(const std::string& path, uint64_t* mtime) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
      return false;
    }
    *mtime = st.st_mtime;
    return true;
  }

  bool up_to_date(const Rule& rule) const {
    if (rule.phony) {
      return false;
    }
    uint64_t target_time = 0;
    if (!stamp(rule.target, &target_time)) {
      return false;
    }
    for (const std::string& dep : rule.deps) {
      uint64_t dep_time = 0;
      if (!stamp(dep, &dep_time) || dep_time >= target_time) {
        return false;
      }
    }
    return true;
  }

  // Built-in compile rules: prefer an existing source next to the .o.
  static bool try_suffix_rule(const std::string& target, Rule* out) {
    if (target.size() < 3 || !target.ends_with(".o")) {
      return false;
    }
    const std::string stem = target.substr(0, target.size() - 2);
    static constexpr struct {
      const char* ext;
      const char* cmd;
    } kRules[] = {
        {".c", "$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<"},
        {".cc", "$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<"},
        {".cpp", "$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<"},
        {".cxx", "$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<"},
        {".C", "$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<"},
        {".s", "$(AS) $(ASFLAGS) -o $@ $<"},
        {".S", "$(CC) $(CPPFLAGS) $(ASFLAGS) -c -o $@ $<"},
    };
    for (const auto& r : kRules) {
      std::string src = stem + r.ext;
      uint64_t unused = 0;
      if (!stamp(src, &unused)) {
        continue;
      }
      out->target = target;
      out->deps = {std::move(src)};
      out->cmds = {r.cmd};
      out->phony = false;
      return true;
    }
    return false;
  }

  void set_auto_vars(const Rule& rule) {
    auto_vars_.clear();
    auto_vars_.emplace_back("@", rule.target);
    std::string all;
    for (size_t i = 0; i < rule.deps.size(); i++) {
      if (i > 0) {
        all.push_back(' ');
      }
      all += rule.deps[i];
    }
    auto_vars_.emplace_back("^", all);
    if (!rule.deps.empty()) {
      auto_vars_.emplace_back("<", rule.deps[0]);
    } else {
      auto_vars_.emplace_back("<", "");
    }
    std::string stem = rule.target;
    if (size_t dot = stem.rfind('.');
        dot != std::string::npos && dot > 0 && stem.find('/') == std::string::npos) {
      stem.resize(dot);
    } else if (size_t slash = stem.rfind('/'); slash != std::string::npos) {
      std::string base = stem.substr(slash + 1);
      if (size_t dot = base.rfind('.'); dot != std::string::npos) {
        stem = stem.substr(0, slash + 1) + base.substr(0, dot);
      }
    }
    auto_vars_.emplace_back("*", stem);
  }

  int run_cmd(const std::string& raw) const {
    std::string cmd = expand(raw, 0);
    bool quiet = silent_;
    bool ignore = false;
    if (!cmd.empty() && cmd[0] == '@') {
      quiet = true;
      cmd.erase(cmd.begin());
    }
    if (!cmd.empty() && cmd[0] == '-') {
      ignore = true;
      cmd.erase(cmd.begin());
    }
    while (!cmd.empty() && (cmd[0] == ' ' || cmd[0] == '\t')) {
      cmd.erase(cmd.begin());
    }
    if (!quiet || dry_) {
      std::println("{}", cmd);
    }
    if (dry_) {
      return 0;
    }
    pid_t pid = ::fork();
    if (pid < 0) {
      std::println(stderr, "make: fork failed");
      return 1;
    }
    if (pid == 0) {
      ::execl("/bin/sh", "sh", "-c", cmd.c_str(), nullptr);
      _exit(127);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) {
      return 1;
    }
    int code = 1;
    if (WIFEXITED(status)) {
      code = WEXITSTATUS(status);
    }
    if (code != 0 && !ignore) {
      std::println(stderr, "make: [{}] error {}", cmd, code);
      return code;
    }
    return 0;
  }

  int build(const std::string& target) {
    if (contains(done_, target)) {
      return 0;
    }
    if (contains(working_, target)) {
      std::println(stderr, "make: circular dependency on {}", target);
      return 1;
    }
    Rule* rule = find_rule(target);
    Rule suffix;
    if (rule == nullptr) {
      if (try_suffix_rule(target, &suffix)) {
        rule = &suffix;
      } else {
        uint64_t mtime = 0;
        if (stamp(target, &mtime)) {
          done_.push_back(target);
          return 0;
        }
        std::println(stderr, "make: no rule to make target '{}'", target);
        return 1;
      }
    }
    working_.push_back(target);
    for (const std::string& dep : rule->deps) {
      if (dep == ".PHONY") {
        continue;
      }
      int status = build(dep);
      if (status != 0) {
        return status;
      }
    }
    working_.pop_back();
    if (up_to_date(*rule)) {
      done_.push_back(target);
      return 0;
    }
    set_auto_vars(*rule);
    for (const std::string& cmd : rule->cmds) {
      int status = run_cmd(cmd);
      if (status != 0) {
        auto_vars_.clear();
        return status;
      }
    }
    auto_vars_.clear();
    done_.push_back(target);
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Make{}.run(argc, argv); }
