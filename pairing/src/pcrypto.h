/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The only file that knows the crypto library (libsodium). Everything else uses these wrappers. */
#ifndef PAIR_PCRYPTO_H
#define PAIR_PCRYPTO_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
/* HKDF (RFC 5869) with SHA-512. outlen <= 255*64. */
int  hkdf_sha512(const uint8_t *ikm, size_t ikmlen, const void *salt, size_t saltlen, const void *info, size_t infolen,
                 uint8_t *out, size_t outlen);
void sha512_n(uint8_t out[64], const uint8_t *const *parts, const size_t *lens, int n);   /* hash of the concatenation */
void sha256_buf(uint8_t out[32], const uint8_t *const *parts, const size_t *lens, int n);  /* hash of the concatenation */
/* AES-128 in CTR mode (FIPS 197 / SP 800-38A, big-endian 128-bit counter block incremented per block): own small implementation, used
   only to hide the MFi signature in /auth-setup. In place or not; n may be any length. */
void aes128_ctr(const uint8_t key[16], const uint8_t iv[16], const uint8_t *in, size_t n, uint8_t *out);
void sha1_buf(uint8_t out[20], const uint8_t *in, size_t n);                              /* FIPS 180-4, for the MFi digest */
/* AEAD: ChaCha20-Poly1305 (RFC 8439), 12-byte nonce, 16-byte tag appended separately. */
void aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
               const uint8_t *in, size_t n, uint8_t *out, uint8_t tag[16]);
int  aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
               const uint8_t *in, size_t n, const uint8_t tag[16], uint8_t *out);              /* 0 ok, -1 bad tag */
int  x25519_keypair_from(uint8_t pk[32], const uint8_t sk[32]);
int  x25519_shared(uint8_t out[32], const uint8_t sk[32], const uint8_t peer_pk[32]);      /* -1 for a low-order point */
void ed25519_from_seed(uint8_t pk[32], const uint8_t seed[32]);
void ed25519_sign(uint8_t sig[64], const uint8_t *m, size_t n, const uint8_t seed[32]);
int  ed25519_verify(const uint8_t sig[64], const uint8_t *m, size_t n, const uint8_t pk[32]);  /* 0 ok */
void random_fill(uint8_t *p, size_t n);
int  pcrypto_init(void);
#endif
