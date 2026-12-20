#include "tls.h"

#include <errno.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <string.h>
#include <unistd.h>

#include <string>

namespace tls {
namespace {

bool psa_ready(std::string& err) {
  static bool ready = false;
  static psa_status_t status = PSA_ERROR_BAD_STATE;
  if (!ready) {
    status = psa_crypto_init();
    ready = true;
  }
  if (status != PSA_SUCCESS) {
    err = "psa_crypto_init failed";
    return false;
  }
  return true;
}

std::string mbedtls_err(int ret) {
  char buf[128];
  mbedtls_strerror(ret, buf, sizeof(buf));
  return buf;
}

int bio_send(void* ctx, const unsigned char* buf, size_t len) {
  int fd = *static_cast<int*>(ctx);
  for (;;) {
    ssize_t n = ::write(fd, buf, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_WRITE;
      return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    if (n == 0) return MBEDTLS_ERR_NET_SEND_FAILED;
    return (int)n;
  }
}

int bio_recv(void* ctx, unsigned char* buf, size_t len) {
  int fd = *static_cast<int*>(ctx);
  for (;;) {
    ssize_t n = ::read(fd, buf, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_READ;
      return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return (int)n;
  }
}

}  // namespace

struct Client::Impl {
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config conf;
  mbedtls_x509_crt cacert;
  int fd = -1;
  bool ready = false;
  bool closed = false;

  Impl() {
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_x509_crt_init(&cacert);
  }

  ~Impl() {
    if (ready && !closed) {
      mbedtls_ssl_close_notify(&ssl);
      closed = true;
    }
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_x509_crt_free(&cacert);
  }
};

Client::Client() : impl_(new Impl) {}

Client::~Client() { delete impl_; }

bool Client::handshake(int fd, std::string_view hostname, std::string_view ca_pem, bool insecure,
                       std::string& err) {
  if (!psa_ready(err)) return false;

  impl_->fd = fd;
  int ret = mbedtls_ssl_config_defaults(&impl_->conf, MBEDTLS_SSL_IS_CLIENT,
                                       MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (ret != 0) {
    err = "tls config: " + mbedtls_err(ret);
    return false;
  }
  if (insecure) {
    mbedtls_ssl_conf_authmode(&impl_->conf, MBEDTLS_SSL_VERIFY_NONE);
  } else {
    if (ca_pem.empty()) {
      err = "https needs a trust anchor (--cacert or --ca-certificate), or -k";
      return false;
    }
    std::string pem(ca_pem);
    if (pem.empty() || pem.back() != '\0') pem.push_back('\0');
    ret = mbedtls_x509_crt_parse(&impl_->cacert, reinterpret_cast<const unsigned char*>(pem.data()),
                                 pem.size());
    if (ret < 0 || impl_->cacert.raw.p == nullptr) {
      err = "trust file: " + mbedtls_err(ret < 0 ? ret : MBEDTLS_ERR_X509_CERT_VERIFY_FAILED);
      return false;
    }
    mbedtls_ssl_conf_ca_chain(&impl_->conf, &impl_->cacert, nullptr);
    mbedtls_ssl_conf_authmode(&impl_->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
  }

  ret = mbedtls_ssl_setup(&impl_->ssl, &impl_->conf);
  if (ret != 0) {
    err = "tls setup: " + mbedtls_err(ret);
    return false;
  }

  if (!hostname.empty()) {
    std::string host(hostname);
    ret = mbedtls_ssl_set_hostname(&impl_->ssl, host.c_str());
    if (ret != 0) {
      err = "tls hostname: " + mbedtls_err(ret);
      return false;
    }
  }

  mbedtls_ssl_set_bio(&impl_->ssl, &impl_->fd, bio_send, bio_recv, nullptr);

  for (;;) {
    ret = mbedtls_ssl_handshake(&impl_->ssl);
    if (ret == 0) break;
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
    uint32_t flags = mbedtls_ssl_get_verify_result(&impl_->ssl);
    if (flags != 0 && flags != (uint32_t)-1) {
      char vbuf[256];
      mbedtls_x509_crt_verify_info(vbuf, sizeof(vbuf), "", flags);
      err = "tls handshake: " + mbedtls_err(ret) + " (" + vbuf + ")";
    } else {
      err = "tls handshake: " + mbedtls_err(ret);
    }
    return false;
  }

  impl_->ready = true;
  return true;
}

bool tls_retry(int ret) {
  return ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE ||
         ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET;
}

bool Client::write_all(const uint8_t* p, size_t n, std::string& err) {
  size_t off = 0;
  while (off < n) {
    int ret = mbedtls_ssl_write(&impl_->ssl, p + off, n - off);
    if (tls_retry(ret)) continue;
    if (ret <= 0) {
      err = "tls write: " + mbedtls_err(ret);
      return false;
    }
    off += (size_t)ret;
  }
  return true;
}

int Client::read_some(uint8_t* p, size_t n, std::string& err) {
  if (n == 0) return 0;
  for (;;) {
    int ret = mbedtls_ssl_read(&impl_->ssl, p, n);
    /* TLS 1.3 servers send NewSessionTicket after the handshake. Mbed TLS
     * reports that as an error; the ticket is already consumed, so read again. */
    if (tls_retry(ret)) continue;
    if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || ret == 0) {
      impl_->closed = true;
      return 0;
    }
    if (ret < 0) {
      err = "tls read: " + mbedtls_err(ret);
      return -1;
    }
    return ret;
  }
}

bool bytes_eq(const uint8_t* a, const uint8_t* b, size_t n) {
  return memcmp(a, b, n) == 0;
}

bool self_test(std::string* err) {
  std::string local;
  std::string& e = err != nullptr ? *err : local;
  if (!psa_ready(e)) return false;

  static const uint8_t msg[] = {'a', 'b', 'c'};
  static const uint8_t expect[32] = {
      0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae,
      0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61,
      0xf2, 0x00, 0x15, 0xad,
  };
  uint8_t out[64];
  size_t out_len = 0;
  psa_status_t st =
      psa_hash_compute(PSA_ALG_SHA_256, msg, sizeof(msg), out, sizeof(out), &out_len);
  if (st != PSA_SUCCESS || out_len != 32 || !bytes_eq(out, expect, 32)) {
    e = "sha-256 self-test failed";
    return false;
  }

  /* RFC 5869 test case 1. */
  static const uint8_t hkdf_ikm[22] = {
      0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
      0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
  };
  static const uint8_t hkdf_salt[13] = {
      0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c,
  };
  static const uint8_t hkdf_info[10] = {
      0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
  };
  static const uint8_t hkdf_okm[42] = {
      0x3c, 0xb2, 0x5f, 0x25, 0xfa, 0xac, 0xd5, 0x7a, 0x90, 0x43, 0x4f, 0x64, 0xd0, 0x36,
      0x2f, 0x2a, 0x2d, 0x2d, 0x0a, 0x90, 0xcf, 0x1a, 0x5a, 0x4c, 0x5d, 0xb0, 0x2d, 0x56,
      0xec, 0xc4, 0xc5, 0xbf, 0x34, 0x00, 0x72, 0x08, 0xd5, 0xb8, 0x87, 0x18, 0x58, 0x65,
  };
  psa_key_derivation_operation_t deriv = PSA_KEY_DERIVATION_OPERATION_INIT;
  st = psa_key_derivation_setup(&deriv, PSA_ALG_HKDF(PSA_ALG_SHA_256));
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_input_bytes(&deriv, PSA_KEY_DERIVATION_INPUT_SALT, hkdf_salt,
                                        sizeof(hkdf_salt));
  }
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_input_bytes(&deriv, PSA_KEY_DERIVATION_INPUT_SECRET, hkdf_ikm,
                                        sizeof(hkdf_ikm));
  }
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_input_bytes(&deriv, PSA_KEY_DERIVATION_INPUT_INFO, hkdf_info,
                                        sizeof(hkdf_info));
  }
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_output_bytes(&deriv, out, sizeof(hkdf_okm));
  }
  psa_key_derivation_abort(&deriv);
  if (st != PSA_SUCCESS || !bytes_eq(out, hkdf_okm, sizeof(hkdf_okm))) {
    e = "hkdf self-test failed";
    return false;
  }

  /* AES-128-GCM: empty plaintext, empty AAD, 96-bit zero IV. */
  static const uint8_t gcm_key[16] = {0};
  static const uint8_t gcm_nonce[12] = {0};
  static const uint8_t gcm_tag[16] = {
      0x58, 0xe2, 0xfc, 0xce, 0xfa, 0x7e, 0x30, 0x61,
      0x36, 0x7f, 0x1d, 0x57, 0xa4, 0xe7, 0x45, 0x5a,
  };
  psa_key_attributes_t attr = psa_key_attributes_init();
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
  psa_set_key_algorithm(&attr, PSA_ALG_GCM);
  psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&attr, 128);
  mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;
  st = psa_import_key(&attr, gcm_key, sizeof(gcm_key), &key);
  uint8_t gcm_out[16];
  size_t gcm_len = 0;
  if (st == PSA_SUCCESS) {
    st = psa_aead_encrypt(key, PSA_ALG_GCM, gcm_nonce, sizeof(gcm_nonce), nullptr, 0, nullptr, 0,
                          gcm_out, sizeof(gcm_out), &gcm_len);
  }
  if (st != PSA_SUCCESS || gcm_len != sizeof(gcm_tag) || !bytes_eq(gcm_out, gcm_tag, sizeof(gcm_tag))) {
    if (!mbedtls_svc_key_id_is_null(key)) psa_destroy_key(key);
    e = "aes-gcm self-test failed";
    return false;
  }
  uint8_t gcm_plain[16];
  size_t plain_len = 0;
  st = psa_aead_decrypt(key, PSA_ALG_GCM, gcm_nonce, sizeof(gcm_nonce), nullptr, 0, gcm_tag,
                        sizeof(gcm_tag), gcm_plain, sizeof(gcm_plain), &plain_len);
  psa_destroy_key(key);
  if (st != PSA_SUCCESS || plain_len != 0) {
    e = "aes-gcm decrypt self-test failed";
    return false;
  }

  /* RFC 7748 X25519. */
  static const uint8_t x_scalar[32] = {
      0xa5, 0x46, 0xe3, 0x6b, 0xf0, 0x52, 0x7c, 0x9d, 0x3b, 0x16, 0x15, 0x4b, 0x82, 0x46, 0x5e, 0xdd,
      0x62, 0x14, 0x4c, 0x0a, 0xc1, 0xfc, 0x5a, 0x18, 0x50, 0x6a, 0x22, 0x44, 0xba, 0x44, 0x9a, 0xc4,
  };
  static const uint8_t x_u[32] = {
      0xe6, 0xdb, 0x68, 0x67, 0x58, 0x30, 0x30, 0xdb, 0x35, 0x94, 0xc1, 0xa4, 0x24, 0xb1, 0x5f, 0x7c,
      0x72, 0x66, 0x24, 0xec, 0x26, 0xb3, 0x35, 0x3b, 0x10, 0xa9, 0x03, 0xa6, 0xd0, 0xab, 0x1c, 0x4c,
  };
  static const uint8_t x_out[32] = {
      0xc3, 0xda, 0x55, 0x37, 0x9d, 0xe9, 0xc6, 0x90, 0x8e, 0x94, 0xea, 0x4d, 0xf2, 0x8d, 0x08, 0x4f,
      0x32, 0xec, 0xcf, 0x03, 0x49, 0x1c, 0x71, 0xf7, 0x54, 0xb4, 0x07, 0x55, 0x77, 0xa2, 0x85, 0x52,
  };
  attr = psa_key_attributes_init();
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
  psa_set_key_algorithm(&attr, PSA_ALG_ECDH);
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
  psa_set_key_bits(&attr, 255);
  key = MBEDTLS_SVC_KEY_ID_INIT;
  st = psa_import_key(&attr, x_scalar, sizeof(x_scalar), &key);
  size_t x_len = 0;
  if (st == PSA_SUCCESS) {
    st = psa_raw_key_agreement(PSA_ALG_ECDH, key, x_u, sizeof(x_u), out, 32, &x_len);
  }
  if (!mbedtls_svc_key_id_is_null(key)) psa_destroy_key(key);
  if (st != PSA_SUCCESS || x_len != 32 || !bytes_eq(out, x_out, 32)) {
    e = "x25519 self-test failed";
    return false;
  }
  return true;
}

}  // namespace tls
