/*
 * /bin/md5sum — MD5 checksums, GNU layout.
 *
 *   md5sum [-b] [-t] [file...]
 *   md5sum -c [--quiet] [--status] [file...]
 *
 * No files, or "-", reads stdin. Text mode (the default) prints two spaces
 * before the name. -b prints a star, which is what -c expects for a binary
 * line. -c reads checksum lines and prints "name: OK" or "name: FAILED".
 */
#include "hash.h"
#include "line_io.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options {
  bool binary = false;
  bool check = false;
  bool quiet = false;
  bool status_only = false;
  std::vector<const char*> files;
};

void usage() {
  std::println(stderr, "usage: md5sum [-bt] [file...]");
  std::println(stderr, "       md5sum -c [--quiet] [--status] [file...]");
}

std::optional<Options> parse(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      std::exit(0);
    }
    if (a == "--") {
      for (int j = i + 1; j < argc; j++) {
        o.files.push_back(argv[j]);
      }
      break;
    }
    if (a == "--quiet") {
      o.quiet = true;
      continue;
    }
    if (a == "--status") {
      o.status_only = true;
      continue;
    }
    if (a.starts_with("-") && a != "-") {
      for (char c : a.substr(1)) {
        if (c == 'b') {
          o.binary = true;
        } else if (c == 't') {
          o.binary = false;
        } else if (c == 'c') {
          o.check = true;
        } else {
          std::println(stderr, "md5sum: invalid option -- '{}'", c);
          usage();
          return std::nullopt;
        }
      }
      continue;
    }
    o.files.push_back(argv[i]);
  }
  if (o.files.empty()) {
    o.files.push_back("-");
  }
  return o;
}

std::string to_hex(const uint8_t* p, int n) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string s;
  s.resize(static_cast<size_t>(n * 2));
  for (int i = 0; i < n; i++) {
    s[static_cast<size_t>(i * 2)] = kHex[p[i] >> 4];
    s[static_cast<size_t>(i * 2 + 1)] = kHex[p[i] & 0xf];
  }
  return s;
}

int from_hex(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

std::string escape_name(std::string_view name) {
  std::string out;
  for (char c : name) {
    if (c == '\\' || c == '\n') {
      out.push_back('\\');
      out.push_back(c == '\n' ? 'n' : '\\');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool hash_fd(int fd, uint8_t out[16]) {
  hash::Digester d;
  d.init(hash::Alg::Md5);
  uint8_t buf[8192];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      return false;
    }
    if (n == 0) {
      break;
    }
    d.update(buf, static_cast<size_t>(n));
  }
  d.final(out);
  return true;
}

int sum_files(const Options& opt) {
  int status = 0;
  for (const char* path : opt.files) {
    auto fd = binutil::open_input(path);
    if (!fd) {
      std::println(stderr, "md5sum: {}: cannot open", path);
      status = 1;
      continue;
    }
    uint8_t dig[16];
    bool ok = hash_fd(*fd, dig);
    binutil::close_input(*fd);
    if (!ok) {
      std::println(stderr, "md5sum: {}: read error", path);
      status = 1;
      continue;
    }
    std::string name = path;
    bool esc = name.find('\\') != std::string::npos || name.find('\n') != std::string::npos;
    std::string shown = esc ? escape_name(name) : name;
    std::string line = to_hex(dig, 16);
    line.push_back(' ');
    line.push_back(opt.binary ? '*' : ' ');
    line += shown;
    if (esc) {
      line = "\\" + line;
    }
    std::println("{}", line);
  }
  return status;
}

bool parse_line(std::string_view line, std::string* hex, std::string* name) {
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    return false;
  }
  bool escaped = false;
  if (line.front() == '\\') {
    escaped = true;
    line.remove_prefix(1);
  }
  if (line.size() < 34) {
    return false;
  }
  for (int i = 0; i < 32; i++) {
    if (from_hex(line[static_cast<size_t>(i)]) < 0) {
      return false;
    }
  }
  if (line[32] != ' ' || (line[33] != ' ' && line[33] != '*')) {
    return false;
  }
  *hex = std::string(line.substr(0, 32));
  std::string raw(line.substr(34));
  if (!escaped) {
    *name = std::move(raw);
    return !name->empty();
  }
  name->clear();
  for (size_t i = 0; i < raw.size(); i++) {
    if (raw[i] == '\\' && i + 1 < raw.size()) {
      char n = raw[++i];
      name->push_back(n == 'n' ? '\n' : n);
    } else {
      name->push_back(raw[i]);
    }
  }
  return !name->empty();
}

bool hex_eq(std::string_view hex, const uint8_t dig[16]) {
  if (hex.size() != 32) {
    return false;
  }
  for (int i = 0; i < 16; i++) {
    int hi = from_hex(hex[static_cast<size_t>(i * 2)]);
    int lo = from_hex(hex[static_cast<size_t>(i * 2 + 1)]);
    if (hi < 0 || lo < 0 || static_cast<uint8_t>((hi << 4) | lo) != dig[i]) {
      return false;
    }
  }
  return true;
}

int check_files(const Options& opt) {
  int status = 0;
  int bad_lines = 0;
  int checked = 0;
  for (const char* path : opt.files) {
    auto fd = binutil::open_input(path);
    if (!fd) {
      std::println(stderr, "md5sum: {}: cannot open", path);
      status = 1;
      continue;
    }
    auto lines = binutil::read_all_lines(*fd);
    binutil::close_input(*fd);
    if (!lines) {
      std::println(stderr, "md5sum: {}: read error", path);
      status = 1;
      continue;
    }
    for (const std::string& line : *lines) {
      std::string hex;
      std::string name;
      if (!parse_line(line, &hex, &name)) {
        if (!line.empty() && line != "\r") {
          bad_lines++;
        }
        continue;
      }
      checked++;
      auto in = binutil::open_input(name.c_str());
      uint8_t dig[16];
      bool opened = static_cast<bool>(in);
      bool hashed = opened && hash_fd(*in, dig);
      if (opened) {
        binutil::close_input(*in);
      }
      bool match = hashed && hex_eq(hex, dig);
      if (!opt.status_only && (!opt.quiet || !match)) {
        std::println("{}: {}", name, match ? "OK" : "FAILED");
      }
      if (!match) {
        if (!opened && !opt.status_only) {
          std::println(stderr, "md5sum: {}: cannot open", name);
        }
        status = 1;
      }
    }
  }
  if (bad_lines > 0) {
    std::println(stderr, "md5sum: WARNING: {} line{} improperly formatted", bad_lines,
                 bad_lines == 1 ? " is" : "s are");
    status = 1;
  }
  if (checked == 0) {
    std::println(stderr, "md5sum: no properly formatted checksum lines found");
    status = 1;
  }
  return status;
}

}  // namespace

int main(int argc, char** argv) {
  auto opt = parse(argc, argv);
  if (!opt) {
    return 2;
  }
  return opt->check ? check_files(*opt) : sum_files(*opt);
}
