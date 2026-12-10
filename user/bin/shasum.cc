/*
 * /bin/shasum — SHA checksums in the same layout as the Perl shasum tool.
 *
 *   shasum [-a 1|224|256|384|512] [-b] [file...]
 *   shasum -c [--quiet] [--status] [file...]
 *
 * The default algorithm is SHA-1. -a selects SHA-224, SHA-256, SHA-384, or
 * SHA-512. Text mode prints two spaces before the name; -b prints a star.
 * -c checks lines produced by this command or by md5sum-style tools.
 */
#include "hash.h"
#include "line_io.h"

#include <unistd.h>

#include <cstdlib>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options {
  hash::Alg alg = hash::Alg::Sha1;
  bool binary = false;
  bool check = false;
  bool quiet = false;
  bool status_only = false;
  std::vector<const char*> files;
};

void usage() {
  std::println(stderr, "usage: shasum [-a 1|224|256|384|512] [-b] [file...]");
  std::println(stderr, "       shasum -c [--quiet] [--status] [file...]");
}

std::optional<hash::Alg> parse_alg(std::string_view s) {
  if (s == "1") {
    return hash::Alg::Sha1;
  }
  if (s == "224") {
    return hash::Alg::Sha224;
  }
  if (s == "256") {
    return hash::Alg::Sha256;
  }
  if (s == "384") {
    return hash::Alg::Sha384;
  }
  if (s == "512") {
    return hash::Alg::Sha512;
  }
  return std::nullopt;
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
    if (a == "-a") {
      if (i + 1 >= argc) {
        usage();
        return std::nullopt;
      }
      auto alg = parse_alg(argv[++i]);
      if (!alg) {
        std::println(stderr, "shasum: unsupported algorithm");
        return std::nullopt;
      }
      o.alg = *alg;
      continue;
    }
    if (a.starts_with("-a") && a.size() > 2) {
      auto alg = parse_alg(a.substr(2));
      if (!alg) {
        std::println(stderr, "shasum: unsupported algorithm");
        return std::nullopt;
      }
      o.alg = *alg;
      continue;
    }
    if (a.starts_with("-") && a != "-") {
      for (char c : a.substr(1)) {
        if (c == 'b') {
          o.binary = true;
        } else if (c == 'c') {
          o.check = true;
        } else {
          std::println(stderr, "shasum: invalid option -- '{}'", c);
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

bool hash_fd(hash::Alg alg, int fd, uint8_t* out, int* len) {
  hash::Digester d;
  d.init(alg);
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
  *len = d.final(out);
  return true;
}

int sum_files(const Options& opt) {
  int status = 0;
  int len = hash::digest_len(opt.alg);
  for (const char* path : opt.files) {
    auto fd = binutil::open_input(path);
    if (!fd) {
      std::println(stderr, "shasum: {}: cannot open", path);
      status = 1;
      continue;
    }
    uint8_t dig[64];
    int got = 0;
    bool ok = hash_fd(opt.alg, *fd, dig, &got);
    binutil::close_input(*fd);
    if (!ok || got != len) {
      std::println(stderr, "shasum: {}: read error", path);
      status = 1;
      continue;
    }
    std::string name = path;
    bool esc = name.find('\\') != std::string::npos || name.find('\n') != std::string::npos;
    std::string shown = esc ? escape_name(name) : name;
    std::string line = to_hex(dig, len);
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
  size_t i = 0;
  while (i < line.size() && from_hex(line[i]) >= 0) {
    i++;
  }
  if (i < 32 || (i & 1) != 0 || i + 2 > line.size()) {
    return false;
  }
  if (line[i] != ' ' || (line[i + 1] != ' ' && line[i + 1] != '*')) {
    return false;
  }
  *hex = std::string(line.substr(0, i));
  std::string raw(line.substr(i + 2));
  if (!escaped) {
    *name = std::move(raw);
    return !name->empty();
  }
  name->clear();
  for (size_t k = 0; k < raw.size(); k++) {
    if (raw[k] == '\\' && k + 1 < raw.size()) {
      char n = raw[++k];
      name->push_back(n == 'n' ? '\n' : n);
    } else {
      name->push_back(raw[k]);
    }
  }
  return !name->empty();
}

hash::Alg alg_from_hex_len(size_t hex_len) {
  switch (hex_len) {
    case 40:
      return hash::Alg::Sha1;
    case 56:
      return hash::Alg::Sha224;
    case 64:
      return hash::Alg::Sha256;
    case 96:
      return hash::Alg::Sha384;
    case 128:
      return hash::Alg::Sha512;
    default:
      return hash::Alg::Sha1;
  }
}

bool hex_eq(std::string_view hex, const uint8_t* dig, int n) {
  if (hex.size() != static_cast<size_t>(n * 2)) {
    return false;
  }
  for (int i = 0; i < n; i++) {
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
      std::println(stderr, "shasum: {}: cannot open", path);
      status = 1;
      continue;
    }
    auto lines = binutil::read_all_lines(*fd);
    binutil::close_input(*fd);
    if (!lines) {
      std::println(stderr, "shasum: {}: read error", path);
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
      hash::Alg alg = opt.alg;
      if (hex.size() != static_cast<size_t>(hash::digest_len(opt.alg) * 2)) {
        alg = alg_from_hex_len(hex.size());
        if (hash::digest_len(alg) * 2 != static_cast<int>(hex.size())) {
          bad_lines++;
          continue;
        }
      }
      checked++;
      auto in = binutil::open_input(name.c_str());
      uint8_t dig[64];
      int got = 0;
      bool opened = static_cast<bool>(in);
      bool hashed = opened && hash_fd(alg, *in, dig, &got);
      if (opened) {
        binutil::close_input(*in);
      }
      bool match = hashed && hex_eq(hex, dig, got);
      if (!opt.status_only && (!opt.quiet || !match)) {
        std::println("{}: {}", name, match ? "OK" : "FAILED");
      }
      if (!match) {
        if (!opened && !opt.status_only) {
          std::println(stderr, "shasum: {}: cannot open", name);
        }
        status = 1;
      }
    }
  }
  if (bad_lines > 0) {
    std::println(stderr, "shasum: WARNING: {} line{} improperly formatted", bad_lines,
                 bad_lines == 1 ? " is" : "s are");
    status = 1;
  }
  if (checked == 0) {
    std::println(stderr, "shasum: no properly formatted checksum lines found");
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
