#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Crypto for a WPA2-PSK (CCMP) supplicant: SHA-1, HMAC-SHA1, PBKDF2 for
 * passphrase -> PMK, the IEEE 802.11 PRF for PMK -> PTK, and AES-128 key
 * unwrap (RFC 3394) for the group key carried in message 3.
 */
namespace WpaCrypto {

void sha1(const uint8_t* data, size_t len, uint8_t out[20]);

void hmac_sha1(const uint8_t* key, size_t key_len, const uint8_t* data,
               size_t len, uint8_t out[20]);

/* PBKDF2-HMAC-SHA1; WPA uses (passphrase, ssid, 4096, 32). */
void pbkdf2_sha1(const uint8_t* pass, size_t pass_len, const uint8_t* salt,
                 size_t salt_len, uint32_t iters, uint8_t* out,
                 size_t out_len);

/* 802.11 PRF: HMAC-SHA1(key, label || 0 || data || counter), concatenated. */
void prf_sha1(const uint8_t* key, size_t key_len, const char* label,
              const uint8_t* data, size_t data_len, uint8_t* out,
              size_t out_len);

/* AES-128 decrypt of one block. */
void aes128_decrypt(const uint8_t key[16], const uint8_t in[16],
                    uint8_t out[16]);

/* RFC 3394 unwrap: |in_len| is a multiple of 8 and >= 24; writes
 * in_len - 8 bytes. False if the integrity check fails. */
bool aes_unwrap(const uint8_t kek[16], const uint8_t* in, size_t in_len,
                uint8_t* out);

}  // namespace WpaCrypto
