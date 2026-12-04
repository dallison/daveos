/*
 * /bin/paste — merge lines of files.
 *
 *   paste [-s] [-d list] file...
 *
 * Without -s, the Nth line of each file is joined. -s joins every line of
 * one file before the next file. The delimiter list cycles; the default
 * is a tab.
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <vector>

namespace {

class Paste {
 public:
  static void usage() {
    std::println(stderr, "usage: paste [-s] [-d list] file...");
  }

  int run(int argc, char** argv) const {
    bool serial = false;
    std::string delim = "\t";
    std::vector<const char*> files;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a == "-s") {
        serial = true;
        continue;
      }
      if (a == "-d") {
        if (i + 1 >= argc) {
          usage();
          return 1;
        }
        delim = decode_delim(argv[++i]);
        continue;
      }
      if (a.starts_with("-") && a != "-") {
        usage();
        return 1;
      }
      files.push_back(argv[i]);
    }
    if (files.empty()) {
      files.push_back("-");
    }
    if (delim.empty()) {
      delim = "\t";
    }
    return serial ? run_serial(files, delim) : run_parallel(files, delim);
  }

 private:
  static std::string decode_delim(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        char c = s[++i];
        if (c == 't') {
          out.push_back('\t');
        } else if (c == 'n') {
          out.push_back('\n');
        } else if (c == '\\') {
          out.push_back('\\');
        } else if (c == '0') {
          out.push_back('\0');
        } else {
          out.push_back(c);
        }
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  }

  static char delim_at(const std::string& delim, size_t i) {
    return delim[i % delim.size()];
  }

  static int run_parallel(const std::vector<const char*>& files,
                          const std::string& delim) const {
    std::vector<int> fds;
    std::vector<binutil::LineReader> readers;
    fds.reserve(files.size());
    for (const char* path : files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "paste: cannot open {}", path);
        return 1;
      }
      fds.push_back(*fd);
    }
    readers.reserve(fds.size());
    for (int fd : fds) {
      readers.emplace_back(fd);
    }
    for (;;) {
      std::vector<std::optional<std::string>> lines;
      bool any = false;
      for (binutil::LineReader& r : readers) {
        auto n = r.next();
        if (!n) {
          std::println(stderr, "paste: read error");
          return 1;
        }
        lines.push_back(std::move(*n));
        if (lines.back().has_value()) {
          any = true;
        }
      }
      if (!any) {
        break;
      }
      std::string out;
      for (size_t i = 0; i < lines.size(); i++) {
        if (i != 0) {
          out.push_back(delim_at(delim, i - 1));
        }
        if (lines[i].has_value()) {
          out += *lines[i];
        }
      }
      if (!binutil::write_line(1, out)) {
        return 1;
      }
    }
    for (int fd : fds) {
      binutil::close_input(fd);
    }
    return 0;
  }

  static int run_serial(const std::vector<const char*>& files,
                        const std::string& delim) {
    for (const char* path : files) {
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "paste: cannot open {}", path);
        return 1;
      }
      binutil::LineReader r(*fd);
      std::string out;
      size_t n = 0;
      for (;;) {
        auto line = r.next();
        if (!line) {
          std::println(stderr, "paste: read error");
          return 1;
        }
        if (!line->has_value()) {
          break;
        }
        if (n != 0) {
          out.push_back(delim_at(delim, n - 1));
        }
        out += **line;
        n++;
      }
      binutil::close_input(*fd);
      if (!binutil::write_line(1, out)) {
        return 1;
      }
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Paste{}.run(argc, argv); }
