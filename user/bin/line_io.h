/*
 * Shared C++26 helpers for DaveOS text/file utilities.
 * Header-only; include with -Iuser/bin.
 */
#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <charconv>
#include <cstdio>
#include <cstring>
#include <expected>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace binutil {

enum class IoErr { Open, Read, Write, Parse };

inline std::string_view io_err_msg(IoErr e) {
  switch (e) {
    case IoErr::Open:
      return "cannot open";
    case IoErr::Read:
      return "read error";
    case IoErr::Write:
      return "write error";
    case IoErr::Parse:
      return "parse error";
  }
  return "error";
}

class LineReader {
 public:
  explicit LineReader(int fd) : fd_(fd) {}

  /* Returns nullopt on EOF; unexpected on hard error. */
  std::expected<std::optional<std::string>, IoErr> next() {
    while (true) {
      if (auto nl = buf_.find('\n'); nl != std::string::npos) {
        std::string line = buf_.substr(0, nl);
        buf_.erase(0, nl + 1);
        return line;
      }
      char chunk[4096];
      ssize_t n = ::read(fd_, chunk, sizeof(chunk));
      if (n < 0) {
        return std::unexpected(IoErr::Read);
      }
      if (n == 0) {
        if (buf_.empty()) {
          return std::nullopt;
        }
        std::string line = std::move(buf_);
        buf_.clear();
        return line;
      }
      buf_.append(chunk, static_cast<size_t>(n));
    }
  }

 private:
  int fd_;
  std::string buf_;
};

inline bool write_all(int fd, std::string_view data) {
  while (!data.empty()) {
    ssize_t w = ::write(fd, data.data(), data.size());
    if (w <= 0) {
      return false;
    }
    data.remove_prefix(static_cast<size_t>(w));
  }
  return true;
}

inline bool write_line(int fd, std::string_view line) {
  return write_all(fd, line) && write_all(fd, "\n");
}

inline std::expected<std::vector<std::string>, IoErr> read_all_lines(int fd) {
  LineReader r(fd);
  std::vector<std::string> out;
  while (true) {
    auto n = r.next();
    if (!n) {
      return std::unexpected(n.error());
    }
    if (!n->has_value()) {
      return out;
    }
    out.push_back(std::move(**n));
  }
}

inline std::optional<long long> parse_ll(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  long long v = 0;
  auto [ptr, ec] =
      std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return std::nullopt;
  }
  return v;
}

inline std::optional<unsigned long long> parse_ull(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  unsigned long long v = 0;
  auto [ptr, ec] =
      std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return std::nullopt;
  }
  return v;
}

/* Open path or stdin when path is "-" / empty. Caller closes if >= 0 and not 0. */
inline std::expected<int, IoErr> open_input(const char* path) {
  if (path == nullptr || path[0] == '\0' || std::strcmp(path, "-") == 0) {
    return 0;
  }
  int fd = ::open(path, O_RDONLY);
  if (fd < 0) {
    return std::unexpected(IoErr::Open);
  }
  return fd;
}

inline void close_input(int fd) {
  if (fd > 0) {
    ::close(fd);
  }
}

inline std::string join_path(std::string_view dir, std::string_view name) {
  if (dir.empty() || dir == ".") {
    return std::string(name);
  }
  if (dir.back() == '/') {
    return std::string(dir) + std::string(name);
  }
  return std::string(dir) + "/" + std::string(name);
}

inline bool is_dot_entry(std::string_view name) {
  return name == "." || name == "..";
}

}  // namespace binutil
