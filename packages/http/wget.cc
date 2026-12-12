/*
 * wget — fetch a URL with the shared HTTP client.
 *
 *   wget [-q] [-O file] [-k] [--ca-certificate=file] [--header Name: value] URL
 *
 * -O - writes the body to stdout. Without -O the file name is the last
 * path segment, or index.html. Redirects are followed. HTTPS checks the
 * server name against a PEM trust file.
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
               "usage: wget [-q] [-O file] [-k] [--ca-certificate=file] [--cacert file] "
               "[--header Name: value] URL\n");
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
  bool quiet = false;
  bool insecure = false;
  bool self_test = false;
  const char* output = nullptr;
  const char* ca = nullptr;
  http::Request request;
  request.method = "GET";
  request.max_redirects = 5;
  const char* url = nullptr;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--self-test") {
      self_test = true;
    } else if (arg == "-q") {
      quiet = true;
    } else if (arg == "-k" || arg == "--no-check-certificate") {
      insecure = true;
    } else if (arg == "-O" && i + 1 < argc) {
      output = argv[++i];
    } else if (arg == "--cacert" && i + 1 < argc) {
      ca = argv[++i];
    } else if (arg.starts_with("--ca-certificate=")) {
      ca = argv[i] + std::strlen("--ca-certificate=");
    } else if (arg == "--header" && i + 1 < argc) {
      std::string h = argv[++i];
      auto colon = h.find(':');
      if (colon == std::string::npos || colon == 0) {
        std::fprintf(stderr, "wget: bad header\n");
        return 1;
      }
      std::string value = h.substr(colon + 1);
      while (!value.empty() && value[0] == ' ') value.erase(value.begin());
      request.headers.emplace_back(h.substr(0, colon), value);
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
      std::fprintf(stderr, "wget: %s\n", err.c_str());
      return 1;
    }
    std::printf("ok\n");
    return 0;
  }
  if (url == nullptr) {
    usage();
    return 1;
  }
  request.url = url;
  request.insecure = insecure;
  if (ca != nullptr && !slurp(ca, request.ca_pem)) {
    std::fprintf(stderr, "wget: could not read %s\n", ca);
    return 1;
  }
  bool to_stdout = output != nullptr && std::strcmp(output, "-") == 0;
  std::string path;
  int fd = 1;
  bool opened = false;
  if (!to_stdout) {
    path = output != nullptr ? output : remote_name(url);
    fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
      std::fprintf(stderr, "wget: could not write %s\n", path.c_str());
      return 1;
    }
    opened = true;
    if (!quiet) std::fprintf(stderr, "saving to '%s'\n", path.c_str());
  }
  request.out_fd = fd;
  http::Response response = http::perform(request);
  if (opened) ::close(fd);
  if (!response.error.empty()) {
    if (opened) ::unlink(path.c_str());
    std::fprintf(stderr, "wget: %s\n", response.error.c_str());
    return 1;
  }
  if (response.status < 200 || response.status >= 300) {
    std::fprintf(stderr, "wget: HTTP %d\n", response.status);
    return 8;
  }
  return 0;
}
