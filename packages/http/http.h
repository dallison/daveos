#pragma once

/*
 * One HTTP/1.1 client. curl and wget are front ends over perform().
 * https uses tls::Client. The body is written to out_fd when it is
 * open, otherwise it is collected in Response::body.
 */

#include <string>
#include <utility>
#include <vector>

namespace http {

struct Request {
  std::string method = "GET";
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  std::string ca_pem;
  bool insecure = false;
  int max_redirects = 0;
  int out_fd = -1;
  bool include_headers = false;
};

struct Response {
  int status = 0;
  std::string error;
  std::string final_url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
};

Response perform(const Request& request);

}  // namespace http
