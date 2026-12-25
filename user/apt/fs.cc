// SPDX-License-Identifier: Apache-2.0

#include "fs.h"

#include "unique_fd.h"

#include "hash.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <charconv>
#include <cstring>

namespace apt {

std::string trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return s;
}

Status mkdir_p(std::string_view path, mode_t mode) {
  if (path.empty() || path == "/") {
    return {};
  }
  std::string name(path);
  struct stat st;
  if (::stat(name.c_str(), &st) == 0) {
    if (S_ISDIR(st.st_mode)) {
      return {};
    }
    return std::unexpected(fail("not a directory: " + name));
  }
  size_t slash = name.rfind('/');
  if (slash != std::string::npos && slash > 0) {
    if (auto st_parent = mkdir_p(name.substr(0, slash), mode); !st_parent) {
      return st_parent;
    }
  }
  if (::mkdir(name.c_str(), mode) != 0 && errno != EEXIST) {
    return std::unexpected(fail("cannot create " + name));
  }
  return {};
}

Result<std::vector<uint8_t>> read_file(std::string_view path) {
  std::string name(path);
  UniqueFd fd(::open(name.c_str(), O_RDONLY));
  if (!fd) {
    return std::unexpected(fail("cannot read " + name));
  }
  std::vector<uint8_t> out;
  uint8_t buf[kReadBuf];
  for (;;) {
    ssize_t n = ::read(fd.get(), buf, sizeof(buf));
    if (n < 0) {
      return std::unexpected(fail("cannot read " + name));
    }
    if (n == 0) {
      break;
    }
    out.insert(out.end(), buf, buf + n);
  }
  return out;
}

Status write_file(std::string_view path, std::span<const uint8_t> bytes) {
  std::string name(path);
  UniqueFd fd(::open(name.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644));
  if (!fd) {
    return std::unexpected(fail("cannot write " + name));
  }
  size_t off = 0;
  while (off < bytes.size()) {
    ssize_t w = ::write(fd.get(), bytes.data() + off, bytes.size() - off);
    if (w < 0) {
      return std::unexpected(fail("cannot write " + name));
    }
    off += static_cast<size_t>(w);
  }
  return {};
}

std::string sha256_hex(std::span<const uint8_t> bytes) {
  hash::Sha256 h{};
  hash::sha256_init(&h, false);
  hash::sha256_update(&h, bytes.data(), bytes.size());
  uint8_t out[32];
  hash::sha256_final(&h, out);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex(64, '0');
  for (int i = 0; i < 32; i++) {
    hex[static_cast<size_t>(i) * 2] = kHex[out[i] >> 4];
    hex[static_cast<size_t>(i) * 2 + 1] = kHex[out[i] & 0xf];
  }
  return hex;
}

Result<uint64_t> parse_u64(std::string_view s) {
  if (s.empty()) {
    return std::unexpected(fail("empty integer"));
  }
  uint64_t v = 0;
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr == s.data()) {
    return std::unexpected(fail("bad integer"));
  }
  return v;
}

}  // namespace apt
