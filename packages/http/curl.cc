/*
 * curl — fetch a URL with the shared HTTP client.
 *
 *   curl [-k] [-L] [-f] [-s] [-i] [-o file] [-O] [-X METHOD] [-d data]
 *        [-H Name: value] [--cacert file] URL
 *
 * The body goes to stdout unless -o or -O is set. -L follows redirects.
 * -f makes an HTTP error a failure and suppresses the body. HTTPS checks
 * the server name against a PEM trust file.
 */
#include "crypto.h"
#include "http.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

void usage() {
  std::fprintf(stderr,
               "usage: curl [-kLfsOi] [-o file] [-X method] [-d data] [-H header] "
               "[--cacert file] URL\n");
}

std::string remote_name(std::string_view url) {
  auto scheme = url.find("://");
  std::string_view rest = scheme == std::string_view::npos ? url : url.substr(scheme + 3);
  auto slash = rest.find('/');
  std::string path = slash == std::string_view::npos ? "" : std::string(rest.substr(slash));
  auto cut = path.find_first_of("?#");
  if (cut != std::string::npos) path.resize(cut);
  auto last = path.rfind('/');
  std::string name = last == std::string::npos ? path : path.substr(last + 1);
  if (name.empty() || name == "." || name == "..") name = "index.html";
  return name;
}

bool slurp(const char* path, std::string& out) {
  int fd = ::open(path, O_RDONLY);
  if (fd < 0) return false;
  char buf[4096];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      ::close(fd);
      return false;
    }
    if (n == 0) break;
    out.append(buf, (size_t)n);
  }
  ::close(fd);
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  bool insecure = false;
  bool follow = false;
  bool fail = false;
  bool silent = false;
  bool include = false;
  bool remote = false;
  bool self_test = false;
  bool method_set = false;
  const char* output = nullptr;
  const char* ca = nullptr;
  http::Request request;
  const char* url = nullptr;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--self-test") {
      self_test = true;
    } else if (arg == "-k" || arg == "--insecure") {
      insecure = true;
    } else if (arg == "-L" || arg == "--location") {
      follow = true;
    } else if (arg == "-f" || arg == "--fail") {
      fail = true;
    } else if (arg == "-s" || arg == "--silent") {
      silent = true;
    } else if (arg == "-i" || arg == "--include") {
      include = true;
    } else if (arg == "-O" || arg == "--remote-name") {
      remote = true;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < argc) {
      output = argv[++i];
    } else if ((arg == "-X" || arg == "--request") && i + 1 < argc) {
      request.method = argv[++i];
      method_set = true;
    } else if ((arg == "-d" || arg == "--data") && i + 1 < argc) {
      request.body = argv[++i];
    } else if ((arg == "-H" || arg == "--header") && i + 1 < argc) {
      std::string h = argv[++i];
      auto colon = h.find(':');
      if (colon == std::string::npos || colon == 0) {
        if (!silent) std::fprintf(stderr, "curl: bad header\n");
        return 1;
      }
      std::string value = h.substr(colon + 1);
      while (!value.empty() && value[0] == ' ') value.erase(value.begin());
      request.headers.emplace_back(h.substr(0, colon), value);
    } else if (arg == "--cacert" && i + 1 < argc) {
      ca = argv[++i];
    } else if (arg == "--") {
      if (i + 1 < argc) url = argv[++i];
      break;
    } else if (!arg.empty() && arg[0] == '-') {
      usage();
      return 1;
    } else if (url == nullptr) {
      url = argv[i];
    } else {
      usage();
      return 1;
    }
  }
  if (self_test) {
    std::string err;
    if (!crypto::self_test(&err)) {
      std::fprintf(stderr, "curl: %s\n", err.c_str());
      return 1;
    }
    std::printf("ok\n");
    return 0;
  }
  if (url == nullptr) {
    usage();
    return 1;
  }
  if (!request.body.empty() && !method_set) request.method = "POST";
  if (!request.body.empty()) {
    bool has_type = false;
    for (const auto& h : request.headers) {
      if (h.first.size() == 12) {
        std::string n = h.first;
        for (char& c : n) {
          if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        }
        if (n == "content-type") has_type = true;
      }
    }
    if (!has_type) {
      request.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
    }
  }
  request.url = url;
  request.insecure = insecure;
  request.max_redirects = follow ? 5 : 0;
  request.include_headers = include;
  if (ca != nullptr && !slurp(ca, request.ca_pem)) {
    if (!silent) std::fprintf(stderr, "curl: could not read %s\n", ca);
    return 1;
  }
  std::string path;
  int fd = 1;
  bool opened = false;
  if (remote) path = remote_name(url);
  if (output != nullptr) path = output;
  if (!path.empty() && path != "-") {
    fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
      if (!silent) std::fprintf(stderr, "curl: could not write %s\n", path.c_str());
      return 1;
    }
    opened = true;
  }
  /* -f keeps the body until the status is known, then writes it on success. */
  if (!fail) request.out_fd = fd;
  http::Response response = http::perform(request);
  if (!response.error.empty()) {
    if (opened) {
      ::close(fd);
      ::unlink(path.c_str());
    }
    if (!silent) std::fprintf(stderr, "curl: %s\n", response.error.c_str());
    return 1;
  }
  if (response.status < 200 || response.status >= 300) {
    if (opened) ::close(fd);
    if (!silent) std::fprintf(stderr, "curl: HTTP %d\n", response.status);
    return 22;
  }
  if (fail) {
    size_t off = 0;
    while (off < response.body.size()) {
      ssize_t w = ::write(fd, response.body.data() + off, response.body.size() - off);
      if (w < 0) {
        if (opened) ::close(fd);
        if (!silent) std::fprintf(stderr, "curl: could not write the response\n");
        return 1;
      }
      off += (size_t)w;
    }
  }
  if (opened) ::close(fd);
  return 0;
}
