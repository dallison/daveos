/*
 * /bin/grep — search for a pattern in files (or stdin).
 *
 *   grep [-invchqF] [-e] PATTERN [FILE...]
 *
 * Default matching is a simple BRE subset: literals, '.', '*', '^', '$',
 * and '\' escapes. -F selects fixed-string matching.
 */
#include <fcntl.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options {
  bool ignore_case = false;
  bool invert = false;
  bool line_number = false;
  bool count_only = false;
  bool quiet = false;
  bool no_filename = false;
  bool with_filename = false;
  bool fixed = false;
  std::string pattern;
  std::vector<char*> files;
};

void usage() {
  std::println(stderr, "usage: grep [-invchqF] [-e] PATTERN [FILE...]");
}

char fold(char c, bool ignore_case) {
  if (ignore_case) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return c;
}

bool fixed_match(std::string_view line, std::string_view pat, bool ignore_case) {
  if (pat.empty()) {
    return true;
  }
  if (pat.size() > line.size()) {
    return false;
  }
  for (size_t i = 0; i + pat.size() <= line.size(); i++) {
    bool ok = true;
    for (size_t j = 0; j < pat.size(); j++) {
      if (fold(line[i + j], ignore_case) != fold(pat[j], ignore_case)) {
        ok = false;
        break;
      }
    }
    if (ok) {
      return true;
    }
  }
  return false;
}

/* Match simple BRE at |text| against |pat|. '$' (only) requires end of text. */
bool bre_here(std::string_view text, std::string_view pat, bool ignore_case,
              bool at_start) {
  size_t ti = 0;
  size_t pi = 0;
  while (pi < pat.size()) {
    char pc = pat[pi];
    bool star = false;
    if (pc == '\\' && pi + 1 < pat.size()) {
      pc = pat[pi + 1];
      pi += 2;
    } else if (pc == '.') {
      pi++;
      pc = '\0'; /* wildcard */
    } else if (pc == '^') {
      if (ti != 0 || !at_start) {
        return false;
      }
      pi++;
      continue;
    } else if (pc == '$') {
      return ti == text.size() && (pi + 1 == pat.size());
    } else {
      pi++;
    }
    if (pi < pat.size() && pat[pi] == '*') {
      star = true;
      pi++;
    }
    if (star) {
      /* Greedy then backtrack via recursion on remainder. */
      for (size_t n = text.size() - ti + 1; n > 0; n--) {
        size_t take = n - 1;
        bool ok = true;
        for (size_t k = 0; k < take; k++) {
          char c = text[ti + k];
          if (pc != '\0' && fold(c, ignore_case) != fold(pc, ignore_case)) {
            ok = false;
            break;
          }
        }
        if (!ok) {
          continue;
        }
        if (bre_here(text.substr(ti + take), pat.substr(pi), ignore_case,
                     false)) {
          return true;
        }
      }
      return false;
    }
    if (ti >= text.size()) {
      return false;
    }
    char c = text[ti++];
    if (pc != '\0' && fold(c, ignore_case) != fold(pc, ignore_case)) {
      return false;
    }
  }
  /* Pattern consumed — substring match (end-of-line only via '$' above). */
  return true;
}

bool bre_match(std::string_view line, std::string_view pat, bool ignore_case) {
  if (pat.empty()) {
    return true;
  }
  bool anchored = !pat.empty() && pat[0] == '^';
  if (anchored) {
    return bre_here(line, pat, ignore_case, true);
  }
  for (size_t i = 0; i <= line.size(); i++) {
    if (bre_here(line.substr(i), pat, ignore_case, i == 0)) {
      return true;
    }
  }
  return false;
}

bool matches(std::string_view line, const Options& opt) {
  bool hit = opt.fixed ? fixed_match(line, opt.pattern, opt.ignore_case)
                       : bre_match(line, opt.pattern, opt.ignore_case);
  return opt.invert ? !hit : hit;
}

int grep_fd(int fd, const char* name, const Options& opt, bool show_name) {
  std::string buf;
  char chunk[4096];
  size_t line_no = 0;
  int hits = 0;
  std::string carry;

  auto handle_line = [&](std::string_view line) -> int {
    line_no++;
    if (!matches(line, opt)) {
      return 0;
    }
    hits++;
    if (opt.quiet) {
      return 2; /* found */
    }
    if (opt.count_only) {
      return 0;
    }
    if (show_name) {
      std::printf("%s:", name);
    }
    if (opt.line_number) {
      std::printf("%zu:", line_no);
    }
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    return 0;
  };

  for (;;) {
    ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      std::perror(name != nullptr ? name : "grep");
      return 2;
    }
    if (n == 0) {
      break;
    }
    for (ssize_t i = 0; i < n; i++) {
      if (chunk[i] == '\n') {
        int r = handle_line(carry);
        carry.clear();
        if (r == 2) {
          return 0;
        }
      } else {
        carry.push_back(chunk[i]);
      }
    }
  }
  if (!carry.empty()) {
    int r = handle_line(carry);
    if (r == 2) {
      return 0;
    }
  }
  if (opt.count_only && !opt.quiet) {
    if (show_name) {
      std::printf("%s:", name);
    }
    std::printf("%d\n", hits);
  }
  return hits > 0 ? 0 : 1;
}

bool parse_args(int argc, char** argv, Options* opt) {
  bool pattern_set = false;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "--") {
      for (int j = i + 1; j < argc; j++) {
        if (!pattern_set) {
          opt->pattern = argv[j];
          pattern_set = true;
        } else {
          opt->files.push_back(argv[j]);
        }
      }
      return pattern_set;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
      for (size_t k = 1; k < a.size(); k++) {
        switch (a[k]) {
          case 'i':
            opt->ignore_case = true;
            break;
          case 'n':
            opt->line_number = true;
            break;
          case 'v':
            opt->invert = true;
            break;
          case 'c':
            opt->count_only = true;
            break;
          case 'q':
            opt->quiet = true;
            break;
          case 'h':
            opt->no_filename = true;
            break;
          case 'H':
            opt->with_filename = true;
            break;
          case 'F':
            opt->fixed = true;
            break;
          case 'e':
            if (k + 1 < a.size()) {
              opt->pattern = std::string(a.substr(k + 1));
              pattern_set = true;
              k = a.size();
            } else if (i + 1 < argc) {
              opt->pattern = argv[++i];
              pattern_set = true;
            } else {
              return false;
            }
            break;
          default:
            return false;
        }
      }
      continue;
    }
    if (!pattern_set) {
      opt->pattern = argv[i];
      pattern_set = true;
    } else {
      opt->files.push_back(argv[i]);
    }
  }
  return pattern_set;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt{};
  if (!parse_args(argc, argv, &opt)) {
    usage();
    return 2;
  }

  bool many = opt.files.size() > 1;
  bool show_name =
      opt.with_filename || (many && !opt.no_filename && !opt.files.empty());
  if (opt.no_filename) {
    show_name = false;
  }

  if (opt.files.empty()) {
    int r = grep_fd(0, "(standard input)", opt, false);
    if (opt.quiet) {
      return r == 0 ? 0 : 1;
    }
    return r;
  }

  int worst = 1;
  bool any = false;
  for (char* path : opt.files) {
    if (std::strcmp(path, "-") == 0) {
      int r = grep_fd(0, "(standard input)", opt, show_name);
      if (r == 0) {
        any = true;
        if (opt.quiet) {
          return 0;
        }
      } else if (r == 2) {
        worst = 2;
      }
      continue;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
      std::perror(path);
      worst = 2;
      continue;
    }
    int r = grep_fd(fd, path, opt, show_name);
    close(fd);
    if (r == 0) {
      any = true;
      if (opt.quiet) {
        return 0;
      }
    } else if (r == 2) {
      worst = 2;
    }
  }
  if (worst == 2) {
    return 2;
  }
  return any ? 0 : 1;
}
