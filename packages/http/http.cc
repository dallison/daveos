#include "http.h"

#include "tls.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace http {
namespace {

struct Url {
  std::string scheme;
  std::string host;
  std::string path;
  uint16_t port = 0;
};

bool eq_ci(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = a[i], cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

bool parse_port(std::string_view s, uint16_t& port) {
  if (s.empty() || s.size() > 5) return false;
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  if (v < 1 || v > 65535) return false;
  port = (uint16_t)v;
  return true;
}

bool parse_url(std::string_view in, Url& url, std::string& err) {
  auto hash = in.find('#');
  if (hash != std::string_view::npos) in = in.substr(0, hash);
  auto scheme_end = in.find("://");
  if (scheme_end == std::string_view::npos) {
    err = "url needs a scheme";
    return false;
  }
  url.scheme = std::string(in.substr(0, scheme_end));
  for (char& c : url.scheme) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  }
  if (url.scheme != "http" && url.scheme != "https") {
    err = "only http and https are supported";
    return false;
  }
  in.remove_prefix(scheme_end + 3);
  std::string_view authority;
  std::string_view rest;
  auto slash = in.find('/');
  if (slash == std::string_view::npos) {
    authority = in;
    rest = "/";
  } else {
    authority = in.substr(0, slash);
    rest = in.substr(slash);
  }
  if (authority.empty()) {
    err = "missing host";
    return false;
  }
  if (authority.find('@') != std::string_view::npos) {
    err = "userinfo in urls is not supported";
    return false;
  }
  url.path = std::string(rest.empty() ? "/" : rest);
  uint16_t defport = url.scheme == "https" ? 443 : 80;
  if (authority.front() == '[') {
    auto rb = authority.find(']');
    if (rb == std::string_view::npos) {
      err = "bad ipv6 host";
      return false;
    }
    url.host = std::string(authority.substr(1, rb - 1));
    if (rb + 1 < authority.size()) {
      if (authority[rb + 1] != ':' || !parse_port(authority.substr(rb + 2), url.port)) {
        err = "bad port";
        return false;
      }
    } else {
      url.port = defport;
    }
  } else {
    auto colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      url.host = std::string(authority.substr(0, colon));
      if (!parse_port(authority.substr(colon + 1), url.port)) {
        err = "bad port";
        return false;
      }
    } else {
      url.host = std::string(authority);
      url.port = defport;
    }
  }
  if (url.host.empty()) {
    err = "missing host";
    return false;
  }
  return true;
}

std::string url_string(const Url& url) {
  std::string host = url.host;
  if (host.find(':') != std::string::npos) host = "[" + host + "]";
  bool std_port = (url.scheme == "https" && url.port == 443) || (url.scheme == "http" && url.port == 80);
  std::string out = url.scheme + "://" + host;
  if (!std_port) out += ":" + std::to_string(url.port);
  out += url.path;
  return out;
}

bool resolve(const Url& base, std::string_view loc, Url& out, std::string& err) {
  if (loc.find("://") != std::string_view::npos) return parse_url(loc, out, err);
  if (loc.starts_with("//")) return parse_url(base.scheme + ":" + std::string(loc), out, err);
  out = base;
  std::string ref(loc);
  auto hash = ref.find('#');
  if (hash != std::string::npos) ref.resize(hash);
  if (ref.empty()) return true;
  if (ref[0] == '/') {
    out.path = ref;
    return true;
  }
  std::string path = out.path;
  auto q = path.find('?');
  if (q != std::string::npos) path.resize(q);
  auto slash = path.rfind('/');
  std::string dir = slash == std::string::npos ? "/" : path.substr(0, slash + 1);
  out.path = dir + ref;
  return true;
}

int connect_host(const std::string& host, uint16_t port, std::string& err) {
  char portbuf[8];
  std::snprintf(portbuf, sizeof(portbuf), "%u", port);
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), portbuf, &hints, &res) != 0 || res == nullptr) {
    err = "could not resolve " + host;
    return -1;
  }
  int fd = -1;
  for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
    ::close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0) err = "could not connect to " + host;
  return fd;
}

struct Socket {
  int fd = -1;
  ~Socket() {
    if (fd >= 0) ::close(fd);
  }
};

class Conn {
 public:
  /* Declared before tls so the socket outlives the close_notify. */
  Socket sock;
  tls::Client tls;
  bool https = false;
  int fd() const { return sock.fd; }

  bool write_all(const uint8_t* p, size_t n, std::string& err) {
    if (https) return tls.write_all(p, n, err);
    size_t off = 0;
    while (off < n) {
      ssize_t w = ::write(sock.fd, p + off, n - off);
      if (w < 0) {
        if (errno == EINTR) continue;
        err = "write failed";
        return false;
      }
      if (w == 0) {
        err = "write failed";
        return false;
      }
      off += (size_t)w;
    }
    return true;
  }

  int read_some(uint8_t* p, size_t n, std::string& err) {
    if (https) return tls.read_some(p, n, err);
    for (;;) {
      ssize_t r = ::read(sock.fd, p, n);
      if (r < 0) {
        if (errno == EINTR) continue;
        err = "read failed";
        return -1;
      }
      return (int)r;
    }
  }

};

class Reader {
 public:
  explicit Reader(Conn& conn) : conn_(conn) {}

  bool eof = false;

  bool ensure(size_t n, std::string& err) {
    while (data_.size() - off_ < n && !eof) {
      if (!fill(err)) return false;
    }
    return data_.size() - off_ >= n || eof;
  }

  bool read_exact(size_t n, std::string& out, std::string& err) {
    out.clear();
    while (out.size() < n) {
      if (off_ >= data_.size()) {
        if (eof) {
          err = "connection closed early";
          return false;
        }
        if (!fill(err)) return false;
        if (eof && off_ >= data_.size()) {
          err = "connection closed early";
          return false;
        }
        continue;
      }
      size_t take = data_.size() - off_;
      if (take > n - out.size()) take = n - out.size();
      out.append(data_, off_, take);
      off_ += take;
    }
    return true;
  }

  /* Reads through delim, including it. */
  bool read_until(const char* delim, size_t max, std::string& out, std::string& err) {
    out.clear();
    size_t dlen = std::strlen(delim);
    for (;;) {
      if (data_.size() - off_ >= dlen) {
        size_t at = data_.find(delim, off_);
        if (at != std::string::npos) {
          size_t n = at + dlen - off_;
          if (out.size() + n > max) {
            err = "header too large";
            return false;
          }
          out.append(data_, off_, n);
          off_ += n;
          return true;
        }
      }
      if (out.size() + (data_.size() - off_) > max) {
        err = "header too large";
        return false;
      }
      if (eof) {
        err = "connection closed during headers";
        return false;
      }
      if (!fill(err)) return false;
    }
  }

  bool read_some_body(std::string& chunk, std::string& err) {
    chunk.clear();
    if (off_ >= data_.size()) {
      if (eof) return true;
      if (!fill(err)) return false;
    }
    if (off_ < data_.size()) {
      chunk.assign(data_, off_, data_.size() - off_);
      off_ = data_.size();
    }
    return true;
  }

 private:
  Conn& conn_;
  std::string data_;
  size_t off_ = 0;

  bool fill(std::string& err) {
    if (off_ > 0 && off_ == data_.size()) {
      data_.clear();
      off_ = 0;
    }
    uint8_t tmp[4096];
    int n = conn_.read_some(tmp, sizeof(tmp), err);
    if (n < 0) return false;
    if (n == 0) {
      eof = true;
      return true;
    }
    data_.append((const char*)tmp, (size_t)n);
    return true;
  }
};

bool has_header(const std::vector<std::pair<std::string, std::string>>& headers, const char* name) {
  for (const auto& h : headers) {
    if (eq_ci(h.first, name)) return true;
  }
  return false;
}

const std::string* header_value(const std::vector<std::pair<std::string, std::string>>& headers,
                                const char* name) {
  for (const auto& h : headers) {
    if (eq_ci(h.first, name)) return &h.second;
  }
  return nullptr;
}

bool parse_headers(const std::string& block,
                   std::vector<std::pair<std::string, std::string>>& headers, std::string& err) {
  size_t i = 0;
  while (i < block.size()) {
    size_t end = block.find("\r\n", i);
    if (end == std::string::npos) end = block.size();
    if (end == i) break;
    std::string line = block.substr(i, end - i);
    i = end + 2;
    if (!line.empty() && (line[0] == ' ' || line[0] == '\t')) {
      if (headers.empty()) {
        err = "header continuation without a header";
        return false;
      }
      headers.back().second += " " + line.substr(1);
      continue;
    }
    auto colon = line.find(':');
    if (colon == std::string::npos || colon == 0) {
      err = "bad header";
      return false;
    }
    std::string name = line.substr(0, colon);
    std::string value = line.substr(colon + 1);
    while (!value.empty() && (value[0] == ' ' || value[0] == '\t')) value.erase(value.begin());
    headers.emplace_back(name, value);
  }
  return true;
}

bool write_out(int fd, std::string* mem, const char* p, size_t n, std::string& err) {
  if (n == 0) return true;
  if (mem) {
    if (mem->size() + n > 32u * 1024u * 1024u) {
      err = "response is too large to buffer; write it to a file";
      return false;
    }
    mem->append(p, n);
    return true;
  }
  size_t off = 0;
  while (off < n) {
    ssize_t w = ::write(fd, p + off, n - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      err = "could not write the response";
      return false;
    }
    off += (size_t)w;
  }
  return true;
}

bool discard_or_write(Reader& in, size_t n, int fd, std::string* mem, bool discard,
                      std::string& err) {
  size_t left = n;
  while (left) {
    std::string chunk;
    size_t take = left > 8192 ? 8192 : left;
    if (!in.read_exact(take, chunk, err)) return false;
    if (!discard && !write_out(fd, mem, chunk.data(), chunk.size(), err)) return false;
    left -= chunk.size();
  }
  return true;
}

bool read_chunked(Reader& in, int fd, std::string* mem, bool discard, std::string& err) {
  for (;;) {
    std::string line;
    if (!in.read_until("\r\n", 256, line, err)) return false;
    if (line.size() < 2) {
      err = "bad chunk";
      return false;
    }
    line.resize(line.size() - 2);
    auto semi = line.find(';');
    if (semi != std::string::npos) line.resize(semi);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
    size_t size = 0;
    if (line.empty()) {
      err = "bad chunk size";
      return false;
    }
    for (char c : line) {
      int d;
      if (c >= '0' && c <= '9') d = c - '0';
      else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
      else {
        err = "bad chunk size";
        return false;
      }
      if (size > (SIZE_MAX >> 4)) {
        err = "chunk too large";
        return false;
      }
      size = (size << 4) | (size_t)d;
    }
    if (size == 0) {
      for (;;) {
        std::string trailer;
        if (!in.read_until("\r\n", 65536, trailer, err)) return false;
        if (trailer == "\r\n") return true;
      }
    }
    if (!discard_or_write(in, size, fd, mem, discard, err)) return false;
    std::string crlf;
    if (!in.read_exact(2, crlf, err) || crlf != "\r\n") {
      err = "bad chunk trailer";
      return false;
    }
  }
}

bool read_to_eof(Reader& in, int fd, std::string* mem, bool discard, std::string& err) {
  for (;;) {
    std::string chunk;
    if (!in.read_some_body(chunk, err)) return false;
    if (chunk.empty() && in.eof) return true;
    if (!discard && !write_out(fd, mem, chunk.data(), chunk.size(), err)) return false;
    if (in.eof && chunk.empty()) return true;
  }
}

std::string host_header(const Url& url) {
  std::string host = url.host.find(':') == std::string::npos ? url.host : "[" + url.host + "]";
  bool std_port = (url.scheme == "https" && url.port == 443) || (url.scheme == "http" && url.port == 80);
  if (!std_port) host += ":" + std::to_string(url.port);
  return host;
}

bool is_redirect(int status);

bool one_request(const Request& request, const Url& url, bool follow, Response& response) {
  Conn conn;
  conn.sock.fd = connect_host(url.host, url.port, response.error);
  if (conn.fd() < 0) return false;
  conn.https = url.scheme == "https";
  if (conn.https) {
    if (!conn.tls.handshake(conn.fd(), url.host, request.ca_pem, request.insecure,
                            response.error)) {
      return false;
    }
  }
  std::string msg = request.method + " " + url.path + " HTTP/1.1\r\n";
  if (!has_header(request.headers, "Host")) msg += "Host: " + host_header(url) + "\r\n";
  if (!has_header(request.headers, "User-Agent")) msg += "User-Agent: daveos-http/1.0\r\n";
  if (!has_header(request.headers, "Accept")) msg += "Accept: */*\r\n";
  if (!has_header(request.headers, "Connection")) msg += "Connection: close\r\n";
  for (const auto& h : request.headers) msg += h.first + ": " + h.second + "\r\n";
  if (!request.body.empty() && !has_header(request.headers, "Content-Length")) {
    msg += "Content-Length: " + std::to_string(request.body.size()) + "\r\n";
  }
  msg += "\r\n";
  if (!conn.write_all((const uint8_t*)msg.data(), msg.size(), response.error)) return false;
  if (!request.body.empty() &&
      !conn.write_all((const uint8_t*)request.body.data(), request.body.size(), response.error)) {
    return false;
  }

  Reader in(conn);
  for (;;) {
    std::string header_block;
    if (!in.read_until("\r\n\r\n", 65536, header_block, response.error)) return false;
    if (header_block.size() < 4) {
      response.error = "empty response";
      return false;
    }
    auto line_end = header_block.find("\r\n");
    std::string status = header_block.substr(0, line_end);
    if (status.compare(0, 5, "HTTP/") != 0) {
      response.error = "bad status line";
      return false;
    }
    auto sp1 = status.find(' ');
    if (sp1 == std::string::npos) {
      response.error = "bad status line";
      return false;
    }
    auto sp2 = status.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) sp2 = status.size();
    if (sp2 == sp1 + 1) {
      response.error = "bad status line";
      return false;
    }
    int code = 0;
    for (size_t i = sp1 + 1; i < sp2; ++i) {
      if (status[i] < '0' || status[i] > '9') {
        response.error = "bad status code";
        return false;
      }
      code = code * 10 + (status[i] - '0');
    }
    response.headers.clear();
    if (!parse_headers(header_block.substr(line_end + 2), response.headers, response.error)) {
      return false;
    }
    if (code == 100) continue;
    response.status = code;
    bool head = eq_ci(request.method, "HEAD");
    bool discard = follow && is_redirect(code);
    std::string* mem = request.out_fd < 0 ? &response.body : nullptr;
    int fd = request.out_fd;
    if (request.include_headers && !head && !discard) {
      std::string shown = header_block;
      if (!write_out(fd, mem, shown.data(), shown.size(), response.error)) return false;
    }
    if (head) return true;
    const std::string* te = header_value(response.headers, "Transfer-Encoding");
    if (te && te->find("chunked") != std::string::npos) {
      return read_chunked(in, fd, mem, discard, response.error);
    }
    const std::string* cl = header_value(response.headers, "Content-Length");
    if (cl) {
      size_t n = 0;
      if (cl->empty()) {
        response.error = "bad content length";
        return false;
      }
      for (char c : *cl) {
      if (c < '0' || c > '9' || n > (SIZE_MAX - (size_t)(c - '0')) / 10) {
        response.error = "bad content length";
        return false;
      }
      n = n * 10 + (size_t)(c - '0');
    }
      return discard_or_write(in, n, fd, mem, discard, response.error);
    }
    return read_to_eof(in, fd, mem, discard, response.error);
  }
}

bool is_redirect(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

std::string read_file(const std::string& path, std::string& err) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    err = "could not read " + path;
    return {};
  }
  std::string data;
  char buf[4096];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      err = "could not read " + path;
      return {};
    }
    if (n == 0) break;
    if (data.size() + (size_t)n > 1024 * 1024) {
      ::close(fd);
      err = "trust file is too large";
      return {};
    }
    data.append(buf, (size_t)n);
  }
  ::close(fd);
  return data;
}

}  // namespace

Response perform(const Request& request) {
  Response response;
  Url url;
  if (!parse_url(request.url, url, response.error)) return response;
  Request current = request;
  for (int redirect = 0;; ++redirect) {
    if (current.ca_pem.empty() && url.scheme == "https" && !current.insecure) {
      const char* paths[] = {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem"};
      for (const char* path : paths) {
        std::string ignored;
        std::string pem = read_file(path, ignored);
        if (!pem.empty()) {
          current.ca_pem = std::move(pem);
          break;
        }
      }
    }
    response = Response();
    response.final_url = url_string(url);
    if (!one_request(current, url, redirect < current.max_redirects, response)) return response;
    if (!is_redirect(response.status) || redirect >= current.max_redirects) return response;
    const std::string* loc = header_value(response.headers, "Location");
    if (loc == nullptr) {
      response.error = "redirect without a location";
      return response;
    }
    Url next;
    if (!resolve(url, *loc, next, response.error)) return response;
    if ((response.status == 301 || response.status == 302 || response.status == 303) &&
        eq_ci(current.method, "POST")) {
      current.method = "GET";
      current.body.clear();
    }
    if (response.status == 303 && !eq_ci(current.method, "HEAD")) {
      current.method = "GET";
      current.body.clear();
    }
    url = next;
    response.body.clear();
  }
}

}  // namespace http
