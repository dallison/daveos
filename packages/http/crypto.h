#pragma once

/*
 * Crypto for the HTTP client.
 *
 * SHA-256, HMAC, HKDF, AES-128-GCM, X25519, P-256 ECDSA verify, and
 * RSA PKCS#1 v1.5 / PSS SHA-256 verify. X25519 is a Montgomery ladder
 * with branchless field arithmetic. The others follow the published
 * specifications and are checked by crypto::self_test.
 */

#include <cstddef>
#include <cstdint>
#include <string>

namespace crypto {

void sha256(const uint8_t* data, size_t len, uint8_t out[32]);

void hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* data,
                 size_t data_len, uint8_t out[32]);

/* salt_len == 0 uses a block of zeros, as HKDF specifies. */
void hkdf_extract(const uint8_t* salt, size_t salt_len, const uint8_t* ikm,
                  size_t ikm_len, uint8_t prk[32]);

void hkdf_expand(const uint8_t* prk, size_t prk_len, const uint8_t* info,
                 size_t info_len, uint8_t* out, size_t out_len);

void aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16],
                          uint8_t out[16]);

/* nonce is 12 bytes. tag is 16 bytes. ct may alias pt. */
bool aes128_gcm_encrypt(const uint8_t key[16], const uint8_t nonce[12],
                        const uint8_t* aad, size_t aad_len, const uint8_t* pt,
                        size_t pt_len, uint8_t* ct, uint8_t tag[16]);

bool aes128_gcm_decrypt(const uint8_t key[16], const uint8_t nonce[12],
                        const uint8_t* aad, size_t aad_len, const uint8_t* ct,
                        size_t ct_len, const uint8_t tag[16], uint8_t* pt);

/* scalar is clamped internally. point's top bit is masked. */
void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
void x25519_base(uint8_t out[32], const uint8_t scalar[32]);

/* Uncompressed P-256 public key, SHA-256 digest, raw r and s. */
bool p256_ecdsa_verify(const uint8_t pub_x[32], const uint8_t pub_y[32],
                       const uint8_t hash[32], const uint8_t r[32],
                       const uint8_t s[32]);

/* n and e are unsigned big-endian. Modulus longer than 4096 bits is rejected. */
bool rsa_pkcs1_sha256_verify(const uint8_t* n, size_t n_len, const uint8_t* e,
                             size_t e_len, const uint8_t hash[32],
                             const uint8_t* sig, size_t sig_len);

bool rsa_pss_sha256_verify(const uint8_t* n, size_t n_len, const uint8_t* e,
                           size_t e_len, const uint8_t hash[32],
                           const uint8_t* sig, size_t sig_len);

bool random_bytes(uint8_t* dst, size_t n);

/* Returns false and sets error to the first failing vector. */
bool self_test(std::string* error);

}  // namespace crypto
