/*
 * Minimal AES-128 with nettle's API.
 *
 * mosh's OCB implementation (src/crypto/ocb_internal.cc) can be built against
 * OpenSSL, Apple CommonCrypto or nettle. None of them is available as a
 * WebAssembly library in a-Shell, so the port provides the handful of nettle
 * entry points that ocb_internal.cc uses, implemented in client/src/aes_mini.cc.
 *
 * Only AES-128 is implemented: mosh keys are 128 bits and ocb_internal.cc
 * asserts that.
 */

#ifndef MOSH_ASHELL_NETTLE_AES_H
#define MOSH_ASHELL_NETTLE_AES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AES_BLOCK_SIZE 16
#define AES128_KEY_SIZE 16

/* 11 round keys of 4 words, as in FIPS-197. */
struct aes128_ctx {
  uint32_t rk[44];
};

void nettle_aes128_set_encrypt_key( struct aes128_ctx* ctx, const uint8_t* key );
void nettle_aes128_set_decrypt_key( struct aes128_ctx* ctx, const uint8_t* key );

/* length must be a multiple of AES_BLOCK_SIZE; dst may equal src. */
void nettle_aes128_encrypt( const struct aes128_ctx* ctx, size_t length, uint8_t* dst, const uint8_t* src );
void nettle_aes128_decrypt( const struct aes128_ctx* ctx, size_t length, uint8_t* dst, const uint8_t* src );

#ifdef __cplusplus
}
#endif

#endif /* MOSH_ASHELL_NETTLE_AES_H */
