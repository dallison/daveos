/*
 * /bin/sed — stream editor (subset).
 *
 *   sed [-n] [-e script] [-f file] [script] [file...]
 *
 * Commands: s/pat/repl/[gp], d, p, q. Patterns are fixed strings unless they
 * contain ., *, ^, or $ (simple BRE).
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Sed {
 public:
  enum class CmdKind { Substitute, Delete, Print, Quit };

  struct Command {
    CmdKind kind = CmdKind::Print;
    std::string pat;
    std::string repl;
    bool global = false;
    bool print_flag = false;
  };

  struct Options {
    bool quiet = false;
    std::vector<Command> cmds;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr,
                 "usage: sed [-n] [-e script] [-f file] [script] [file...]");
  }

  static bool has_meta(std::string_view pat) {
    return pat.find_first_of(".*^$") != std::string_view::npos;
  }

  /* Return length of match at |text| start, or nullopt. */
  static std::optional<size_t> match_at(std::string_view text,
                                        std::string_view pat) {
    if (pat.empty()) {
      return 0;
    }
    size_t ti = 0;
    size_t pi = 0;
    while (pi < pat.size()) {
      if (pat[pi] == '^') {
        if (ti != 0) {
          return std::nullopt;
        }
        pi++;
        continue;
      }
      if (pat[pi] == '$') {
        if (ti == text.size() && pi + 1 == pat.size()) {
          return ti;
        }
        return std::nullopt;
      }
      char pc = pat[pi++];
      bool star = false;
      bool any = false;
      if (pc == '.') {
        any = true;
      }
      if (pi < pat.size() && pat[pi] == '*') {
        star = true;
        pi++;
      }
      if (star) {
        size_t saved_ti = ti;
        size_t max = text.size() - ti;
        for (size_t n = max + 1; n > 0; n--) {
          size_t take = n - 1;
          bool ok = true;
          for (size_t k = 0; k < take; k++) {
            if (!any && text[saved_ti + k] != pc) {
              ok = false;
              break;
            }
          }
          if (!ok) {
            continue;
          }
          auto rest = match_at(text.substr(saved_ti + take), pat.substr(pi));
          if (rest) {
            return saved_ti + take + *rest;
          }
        }
        return std::nullopt;
      }
      if (ti >= text.size()) {
        return std::nullopt;
      }
      if (!any && text[ti] != pc) {
        return std::nullopt;
      }
      ti++;
    }
    return ti;
  }

  static std::optional<std::pair<size_t, size_t>> find_match(
      std::string_view text, std::string_view pat, size_t from) {
    if (!has_meta(pat)) {
      auto pos = text.find(pat, from);
      if (pos == std::string_view::npos) {
        return std::nullopt;
      }
      return std::pair{pos, pat.size()};
    }
    bool anchor_start = !pat.empty() && pat.front() == '^';
    size_t begin = from;
    size_t end = anchor_start ? from + 1 : text.size() + 1;
    for (size_t i = begin; i < end; i++) {
      if (anchor_start && i != 0) {
        break;
      }
      auto len = match_at(text.substr(i), pat);
      if (len) {
        return std::pair{i, *len};
      }
    }
    return std::nullopt;
  }

  static std::string substitute(const Command& c, std::string line,
                                bool* changed) {
    *changed = false;
    std::string out;
    size_t i = 0;
    while (i <= line.size()) {
      auto m = find_match(line, c.pat, i);
      if (!m) {
        out.append(line.substr(i));
        break;
      }
      out.append(line.substr(i, m->first - i));
      out.append(c.repl);
      *changed = true;
      i = m->first + (m->second == 0 ? 1 : m->second);
      if (!c.global) {
        out.append(line.substr(i));
        break;
      }
      if (m->second == 0 && i > line.size()) {
        break;
      }
    }
    return out;
  }

  static std::optional<Command> parse_command(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
      s.remove_prefix(1);
    }
    if (s.empty() || s.front() == '#') {
      return std::nullopt;
    }
    Command c;
    if (s.front() == 'd') {
      c.kind = CmdKind::Delete;
      return c;
    }
    if (s.front() == 'p') {
      c.kind = CmdKind::Print;
      return c;
    }
    if (s.front() == 'q') {
      c.kind = CmdKind::Quit;
      return c;
    }
    if (s.front() != 's' || s.size() < 4) {
      std::println(stderr, "sed: unsupported command '{}'", s);
      return Command{}; /* mark invalid via empty pat + Substitute */
    }
    char delim = s[1];
    s.remove_prefix(2);
    auto p1 = s.find(delim);
    if (p1 == std::string_view::npos) {
      std::println(stderr, "sed: bad substitute");
      return std::nullopt;
    }
    c.pat = std::string(s.substr(0, p1));
    s.remove_prefix(p1 + 1);
    auto p2 = s.find(delim);
    if (p2 == std::string_view::npos) {
      std::println(stderr, "sed: bad substitute");
      return std::nullopt;
    }
    c.repl = std::string(s.substr(0, p2));
    s.remove_prefix(p2 + 1);
    c.kind = CmdKind::Substitute;
    for (char f : s) {
      if (f == 'g') {
        c.global = true;
      } else if (f == 'p') {
        c.print_flag = true;
      }
    }
    return c;
  }

  static bool append_script(std::string_view script,
                            std::vector<Command>* out) {
    while (!script.empty()) {
      size_t cut = script.find_first_of(";\n");
      std::string_view one =
          cut == std::string_view::npos ? script : script.substr(0, cut);
      if (cut == std::string_view::npos) {
        script = {};
      } else {
        script.remove_prefix(cut + 1);
      }
      while (!one.empty() && (one.front() == ' ' || one.front() == '\t')) {
        one.remove_prefix(1);
      }
      if (one.empty() || one.front() == '#') {
        continue;
      }
      auto cmd = parse_command(one);
      if (!cmd) {
        return false;
      }
      if (cmd->kind == CmdKind::Substitute && cmd->pat.empty() &&
          one.front() != 's') {
        return false;
      }
      /* Detect the "unsupported" sentinel from parse_command. */
      if (one.front() != 's' && one.front() != 'd' && one.front() != 'p' &&
          one.front() != 'q') {
        return false;
      }
      out->push_back(*cmd);
    }
    return true;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    bool saw_script = false;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-n") {
        o.quiet = true;
        continue;
      }
      if (a == "-e") {
        if (i + 1 >= argc || !append_script(argv[++i], &o.cmds)) {
          return std::nullopt;
        }
        saw_script = true;
        continue;
      }
      if (a == "-f") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto fd = binutil::open_input(argv[++i]);
        if (!fd) {
          std::println(stderr, "sed: cannot open script");
          return std::nullopt;
        }
        auto lines = binutil::read_all_lines(*fd);
        binutil::close_input(*fd);
        if (!lines) {
          return std::nullopt;
        }
        for (const auto& line : *lines) {
          if (!append_script(line, &o.cmds)) {
            return std::nullopt;
          }
        }
        saw_script = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "sed: invalid option '{}'", a);
        return std::nullopt;
      }
      if (!saw_script) {
        if (!append_script(a, &o.cmds)) {
          return std::nullopt;
        }
        saw_script = true;
        continue;
      }
      o.files.push_back(argv[i]);
    }
    if (!saw_script || o.cmds.empty()) {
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
    bool quit = false;
    for (const char* path : opt.files) {
      if (quit) {
        break;
      }
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "sed: {}: {}", path,
                     binutil::io_err_msg(fd.error()));
        status = 1;
        continue;
      }
      binutil::LineReader r(*fd);
      while (!quit) {
        auto line = r.next();
        if (!line) {
          status = 1;
          break;
        }
        if (!line->has_value()) {
          break;
        }
        std::string cur = std::move(**line);
        bool deleted = false;
        for (const auto& cmd : opt.cmds) {
          switch (cmd.kind) {
            case CmdKind::Delete:
              deleted = true;
              break;
            case CmdKind::Quit:
              quit = true;
              break;
            case CmdKind::Print:
              if (!binutil::write_line(1, cur)) {
                status = 1;
              }
              break;
            case CmdKind::Substitute: {
              bool changed = false;
              cur = substitute(cmd, std::move(cur), &changed);
              if (cmd.print_flag && changed &&
                  !binutil::write_line(1, cur)) {
                status = 1;
              }
              break;
            }
          }
          if (deleted || quit) {
            break;
          }
        }
        if (!deleted && !opt.quiet && !binutil::write_line(1, cur)) {
          status = 1;
        }
      }
      binutil::close_input(*fd);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Sed::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Sed{}.run(*opt);
}
