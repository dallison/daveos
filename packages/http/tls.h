#pragma once

/*
 * TLS 1.3 client for one suite: TLS_AES_128_GCM_SHA256 with X25519.
 * Server authentication is ECDSA P-256 or RSA PKCS#1 / PSS with SHA-256,
 * checked against PEM trust anchors. Other versions and cipher suites
 * are rejected.
 */

#include <cstdint>
#include <string>
#include <string_view>

namespace tls {

class Client {
 public:
  Client();
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  /* fd is a connected socket. ca_pem is the PEM trust file contents. */
  bool handshake(int fd, std::string_view hostname, std::string_view ca_pem, bool insecure,
                 std::string& err);
  bool write_all(const uint8_t* p, size_t n, std::string& err);
  /* >0 bytes, 0 on a clean close, -1 on error. */
  int read_some(uint8_t* p, size_t n, std::string& err);

 private:
  struct Impl;
  Impl* impl_;
};

}  // namespace tls
