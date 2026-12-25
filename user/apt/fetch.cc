// SPDX-License-Identifier: Apache-2.0

#include "fetch.h"

#include "fs.h"
#include "http.h"

#include <span>

namespace apt {
namespace {

std::string header_lower(std::string name) {
  return lower(std::move(name));
}

Result<size_t> content_range_total(std::string_view value) {
  size_t slash = value.rfind('/');
  if (slash == std::string_view::npos || slash + 1 >= value.size() ||
      value[slash + 1] == '*') {
    return std::unexpected(fail("bad content-range"));
  }
  std::string_view digits = value.substr(slash + 1);
  size_t n = 0;
  while (n < digits.size() && digits[n] >= '0' && digits[n] <= '9') {
    n++;
  }
  return parse_u64(digits.substr(0, n));
}

}  // namespace

Result<std::string> Fetcher::body(std::string_view url) const {
  http::Request req;
  req.url = std::string(url);
  req.max_redirects = kMaxRedirects;
  http::Response resp = http::perform(req);
  if (!resp.error.empty()) {
    return std::unexpected(fail(resp.error));
  }
  if (resp.status != 200) {
    return std::unexpected(
        fail(std::string(url) + ": HTTP " + std::to_string(resp.status)));
  }
  return std::move(resp.body);
}

Status Fetcher::to_file(std::string_view url, std::string_view path) const {
  size_t slash = path.rfind('/');
  if (slash != std::string_view::npos) {
    if (auto st = mkdir_p(path.substr(0, slash), 0755); !st) {
      return st;
    }
  }
  /* Download in 512 KiB ranges. A single GET of Packages.xz is several
   * megabytes, and the current TCP stack truncates transfers that long. */
  std::string all;
  size_t off = 0;
  size_t total = 0;
  bool have_total = false;
  for (int hop = 0; hop < kMaxRangeHops; hop++) {
    http::Request req;
    req.url = std::string(url);
    req.max_redirects = kMaxRedirects;
    size_t end = off + kRangeChunk - 1;
    req.headers.emplace_back("Range", "bytes=" + std::to_string(off) + "-" +
                                          std::to_string(end));
    http::Response resp = http::perform(req);
    if (!resp.error.empty()) {
      return std::unexpected(fail(resp.error));
    }
    if (resp.status == 200) {
      all = std::move(resp.body);
      break;
    }
    if (resp.status == 416) {
      break;
    }
    if (resp.status != 206) {
      return std::unexpected(
          fail(std::string(url) + ": HTTP " + std::to_string(resp.status)));
    }
    if (resp.body.empty()) {
      return std::unexpected(fail(std::string(url) + ": empty range"));
    }
    all.append(resp.body);
    off += resp.body.size();
    for (const auto& h : resp.headers) {
      if (header_lower(h.first) != "content-range") {
        continue;
      }
      if (auto n = content_range_total(h.second)) {
        total = *n;
        have_total = total > 0;
      }
    }
    if (have_total && off >= total) {
      break;
    }
    if (!have_total && resp.body.size() < kRangeChunk) {
      break;
    }
  }
  if (all.empty()) {
    return std::unexpected(fail(std::string(url) + ": empty download"));
  }
  return write_file(path, std::span<const uint8_t>(
                              reinterpret_cast<const uint8_t*>(all.data()),
                              all.size()));
}

}  // namespace apt
