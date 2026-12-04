/*
 * /bin/join — join two sorted files on a common field.
 *
 *   join [-t c] [-1 N] [-2 N] [-a 1|2] file1 file2
 *
 * Fields are numbered from 1. The default separator is whitespace, and
 * the files must already be sorted on the join field.
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Join {
 public:
  static void usage() {
    std::println(stderr,
                 "usage: join [-t c] [-1 N] [-2 N] [-a 1|2] file1 file2");
  }

  int run(int argc, char** argv) const {
    char sep = 0;
    bool have_sep = false;
    int field1 = 1;
    int field2 = 1;
    bool unpaired1 = false;
    bool unpaired2 = false;
    const char* files[2] = {nullptr, nullptr};
    int nfiles = 0;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a == "-t") {
        if (i + 1 >= argc || argv[i + 1][0] == '\0') {
          usage();
          return 1;
        }
        sep = argv[++i][0];
        have_sep = true;
        continue;
      }
      if (a == "-1" || a == "-2") {
        if (i + 1 >= argc) {
          usage();
          return 1;
        }
        auto n = binutil::parse_ll(argv[++i]);
        if (!n || *n < 1) {
          std::println(stderr, "join: bad field number");
          return 1;
        }
        if (a == "-1") {
          field1 = static_cast<int>(*n);
        } else {
          field2 = static_cast<int>(*n);
        }
        continue;
      }
      if (a == "-a") {
        if (i + 1 >= argc) {
          usage();
          return 1;
        }
        std::string_view which = argv[++i];
        if (which == "1") {
          unpaired1 = true;
        } else if (which == "2") {
          unpaired2 = true;
        } else {
          usage();
          return 1;
        }
        continue;
      }
      if (a.starts_with("-") && a != "-") {
        usage();
        return 1;
      }
      if (nfiles == 2) {
        usage();
        return 1;
      }
      files[nfiles++] = argv[i];
    }
    if (nfiles != 2) {
      usage();
      return 1;
    }
    auto lines1 = load(files[0]);
    auto lines2 = load(files[1]);
    if (!lines1 || !lines2) {
      return 1;
    }
    size_t i = 0;
    size_t j = 0;
    while (i < lines1->size() || j < lines2->size()) {
      if (j == lines2->size() ||
          (i < lines1->size() && key((*lines1)[i], field1, sep, have_sep) <
                                     key((*lines2)[j], field2, sep, have_sep))) {
        if (unpaired1) {
          emit_unpaired((*lines1)[i], field1, sep, have_sep);
        }
        i++;
        continue;
      }
      if (i == lines1->size() ||
          key((*lines1)[i], field1, sep, have_sep) >
              key((*lines2)[j], field2, sep, have_sep)) {
        if (unpaired2) {
          emit_unpaired((*lines2)[j], field2, sep, have_sep);
        }
        j++;
        continue;
      }
      std::string k = key((*lines1)[i], field1, sep, have_sep);
      size_t i2 = i;
      size_t j2 = j;
      while (i2 < lines1->size() &&
             key((*lines1)[i2], field1, sep, have_sep) == k) {
        i2++;
      }
      while (j2 < lines2->size() &&
             key((*lines2)[j2], field2, sep, have_sep) == k) {
        j2++;
      }
      for (size_t a = i; a < i2; a++) {
        for (size_t b = j; b < j2; b++) {
          emit_pair(k, (*lines1)[a], field1, (*lines2)[b], field2, sep,
                    have_sep);
        }
      }
      i = i2;
      j = j2;
    }
    return 0;
  }

 private:
  static std::optional<std::vector<std::string>> load(const char* path) {
    auto fd = binutil::open_input(path);
    if (!fd) {
      std::println(stderr, "join: cannot open {}", path);
      return std::nullopt;
    }
    auto lines = binutil::read_all_lines(*fd);
    binutil::close_input(*fd);
    if (!lines) {
      std::println(stderr, "join: read error");
      return std::nullopt;
    }
    return *lines;
  }

  static std::vector<std::string> fields(std::string_view line, char sep,
                                         bool have_sep) {
    std::vector<std::string> out;
    if (!have_sep) {
      size_t i = 0;
      while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
          i++;
        }
        if (i >= line.size()) {
          break;
        }
        size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t') {
          i++;
        }
        out.emplace_back(line.substr(start, i - start));
      }
      return out;
    }
    size_t start = 0;
    for (size_t i = 0; i <= line.size(); i++) {
      if (i == line.size() || line[i] == sep) {
        out.emplace_back(line.substr(start, i - start));
        start = i + 1;
      }
    }
    return out;
  }

  static std::string key(const std::string& line, int field, char sep,
                         bool have_sep) {
    auto f = fields(line, sep, have_sep);
    if (field < 1 || static_cast<size_t>(field) > f.size()) {
      return "";
    }
    return f[static_cast<size_t>(field - 1)];
  }

  static char out_sep(char sep, bool have_sep) { return have_sep ? sep : ' '; }

  static void emit_rest(std::string* out, const std::vector<std::string>& f,
                        int skip, char os) {
    for (size_t i = 0; i < f.size(); i++) {
      if (static_cast<int>(i) == skip - 1) {
        continue;
      }
      out->push_back(os);
      *out += f[i];
    }
  }

  static void emit_pair(const std::string& k, const std::string& a, int fa,
                        const std::string& b, int fb, char sep, bool have_sep) {
    char os = out_sep(sep, have_sep);
    std::string out = k;
    emit_rest(&out, fields(a, sep, have_sep), fa, os);
    emit_rest(&out, fields(b, sep, have_sep), fb, os);
    binutil::write_line(1, out);
  }

  static void emit_unpaired(const std::string& line, int field, char sep,
                            bool have_sep) {
    char os = out_sep(sep, have_sep);
    std::string out = key(line, field, sep, have_sep);
    emit_rest(&out, fields(line, sep, have_sep), field, os);
    binutil::write_line(1, out);
  }
};

}  // namespace

int main(int argc, char** argv) { return Join{}.run(argc, argv); }
