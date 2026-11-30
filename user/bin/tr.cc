/*
 * /bin/tr — translate or delete characters.
 *
 *   tr [-cds] SET1 [SET2]
 *
 * Sets support ranges like A-Z and escapes \n \t \r \\.
 */
#include "line_io.h"

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Tr {
 public:
  struct Options {
    bool complement = false;
    bool delete_set = false;
    bool squeeze = false;
    std::string set1;
    std::string set2;
  };

  static void usage() {
    std::println(stderr, "usage: tr [-cds] SET1 [SET2]");
  }

  static std::string expand(std::string_view in) {
    std::string out;
    for (size_t i = 0; i < in.size(); i++) {
      char c = in[i];
      if (c == '\\' && i + 1 < in.size()) {
        char e = in[++i];
        switch (e) {
          case 'n':
            out.push_back('\n');
            break;
          case 't':
            out.push_back('\t');
            break;
          case 'r':
            out.push_back('\r');
            break;
          case '\\':
            out.push_back('\\');
            break;
          default:
            out.push_back(e);
            break;
        }
        continue;
      }
      if (i + 2 < in.size() && in[i + 1] == '-' &&
          static_cast<unsigned char>(in[i]) <=
              static_cast<unsigned char>(in[i + 2])) {
        for (unsigned ch = static_cast<unsigned char>(in[i]);
             ch <= static_cast<unsigned char>(in[i + 2]); ch++) {
          out.push_back(static_cast<char>(ch));
        }
        i += 2;
        continue;
      }
      out.push_back(c);
    }
    return out;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    int i = 1;
    for (; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (!a.starts_with("-") || a == "-") {
        break;
      }
      for (char c : a.substr(1)) {
        switch (c) {
          case 'c':
          case 'C':
            o.complement = true;
            break;
          case 'd':
            o.delete_set = true;
            break;
          case 's':
            o.squeeze = true;
            break;
          default:
            std::println(stderr, "tr: invalid option -- '{}'", c);
            return std::nullopt;
        }
      }
    }
    if (i >= argc) {
      usage();
      return std::nullopt;
    }
    o.set1 = expand(argv[i++]);
    if (i < argc) {
      o.set2 = expand(argv[i++]);
    }
    if (i != argc) {
      usage();
      return std::nullopt;
    }
    if (!o.delete_set && o.set2.empty()) {
      std::println(stderr, "tr: missing SET2");
      return std::nullopt;
    }
    return o;
  }

  int run(const Options& opt) const {
    bool del[256]{};
    unsigned char map[256];
    for (int i = 0; i < 256; i++) {
      map[i] = static_cast<unsigned char>(i);
    }

    if (opt.delete_set) {
      bool in_set[256]{};
      for (unsigned char c : opt.set1) {
        in_set[c] = true;
      }
      for (int i = 0; i < 256; i++) {
        bool hit = in_set[i];
        if (opt.complement) {
          hit = !hit;
        }
        del[i] = hit;
      }
    } else {
      std::string from = opt.set1;
      std::string to = opt.set2;
      if (opt.complement) {
        std::string comp;
        bool in_set[256]{};
        for (unsigned char c : from) {
          in_set[c] = true;
        }
        for (int i = 0; i < 256; i++) {
          if (!in_set[i]) {
            comp.push_back(static_cast<char>(i));
          }
        }
        from = std::move(comp);
      }
      if (to.empty()) {
        to.push_back('\0');
      }
      while (to.size() < from.size()) {
        to.push_back(to.back());
      }
      for (size_t i = 0; i < from.size(); i++) {
        map[static_cast<unsigned char>(from[i])] =
            static_cast<unsigned char>(to[i]);
      }
    }

    char buf[4096];
    int last = -1;
    for (;;) {
      ssize_t n = ::read(0, buf, sizeof(buf));
      if (n < 0) {
        return 1;
      }
      if (n == 0) {
        break;
      }
      std::string out;
      out.reserve(static_cast<size_t>(n));
      for (ssize_t i = 0; i < n; i++) {
        unsigned char c = static_cast<unsigned char>(buf[i]);
        if (opt.delete_set) {
          if (del[c]) {
            continue;
          }
        } else {
          c = map[c];
        }
        if (opt.squeeze && last == static_cast<int>(c)) {
          continue;
        }
        out.push_back(static_cast<char>(c));
        last = c;
      }
      if (!binutil::write_all(1, out)) {
        return 1;
      }
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Tr::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Tr{}.run(*opt);
}
