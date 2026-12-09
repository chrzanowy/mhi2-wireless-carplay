/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pcrypto.h"
#include <sodium.h>
#include <string.h>

int pcrypto_init(void) { return sodium_init() < 0 ? -1 : 0; }

int hkdf_sha512(const uint8_t *ikm, size_t ikmlen, const void *salt, size_t saltlen, const void *info, size_t infolen,
                uint8_t *out, size_t outlen)
{
    uint8_t prk[64], t[64], ctr = 1;
    size_t have = 0, tl = 0;
    if (outlen > 255 * 64) return -1;
    static const uint8_t zero[64];
    crypto_auth_hmacsha512_state st;
    crypto_auth_hmacsha512_init(&st, salt && saltlen ? salt : zero, salt && saltlen ? saltlen : 64);
    crypto_auth_hmacsha512_update(&st, ikm, ikmlen);
    crypto_auth_hmacsha512_final(&st, prk);
    while (have < outlen) {
        crypto_auth_hmacsha512_init(&st, prk, 64);
        if (tl) crypto_auth_hmacsha512_update(&st, t, tl);
        if (infolen) crypto_auth_hmacsha512_update(&st, info, infolen);
        crypto_auth_hmacsha512_update(&st, &ctr, 1);
        crypto_auth_hmacsha512_final(&st, t);
        tl = 64; ctr++;
        size_t c = outlen - have > 64 ? 64 : outlen - have;
        memcpy(out + have, t, c); have += c;
    }
    sodium_memzero(prk, sizeof prk); sodium_memzero(t, sizeof t);
    return 0;
}
void sha512_n(uint8_t out[64], const uint8_t *const *parts, const size_t *lens, int n)
{
    crypto_hash_sha512_state st;
    crypto_hash_sha512_init(&st);
    for (int i = 0; i < n; i++) if (lens[i]) crypto_hash_sha512_update(&st, parts[i], lens[i]);
    crypto_hash_sha512_final(&st, out);
}
void sha256_buf(uint8_t out[32], const uint8_t *const *parts, const size_t *lens, int n)
{
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    for (int i = 0; i < n; i++) if (lens[i]) crypto_hash_sha256_update(&st, parts[i], lens[i]);
    crypto_hash_sha256_final(&st, out);
}
/* AES-128 encryption only (CTR mode needs no decryption). S-box computed from its definition (inverse in GF(2^8) plus the affine
   map), so there is no table to mistype; checked against FIPS 197 and SP 800-38A known answers in the tests. */
static uint8_t aes_sbox[256]; static int aes_ready;
static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    while (b) { if (b & 1) p ^= a; a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0)); b >>= 1; }
    return p;
}
static void aes_init(void)
{
    if (aes_ready) return;
    for (int i = 0; i < 256; i++) {
        uint8_t inv = 0, x;
        if (i) for (int j = 1; j < 256; j++) if (gmul((uint8_t)i, (uint8_t)j) == 1) { inv = (uint8_t)j; break; }
        x = inv;
        uint8_t s = inv;
        for (int r = 0; r < 4; r++) { x = (uint8_t)((x << 1) | (x >> 7)); s ^= x; }
        aes_sbox[i] = s ^ 0x63;
    }
    aes_ready = 1;
}
static void aes128_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16], t[16];
    for (int i = 0; i < 16; i++) s[i] = in[i] ^ rk[i];
    for (int r = 1; r <= 10; r++) {
        for (int i = 0; i < 16; i++) t[i] = aes_sbox[s[i]];
        /* ShiftRows (column-major state: byte i is row i%4, column i/4) */
        for (int c = 0; c < 4; c++) for (int row = 0; row < 4; row++) s[4 * c + row] = t[4 * ((c + row) % 4) + row];
        if (r < 10)
            for (int c = 0; c < 4; c++) {
                uint8_t *p = s + 4 * c, a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
                p[0] = (uint8_t)(gmul(a0, 2) ^ gmul(a1, 3) ^ a2 ^ a3);
                p[1] = (uint8_t)(a0 ^ gmul(a1, 2) ^ gmul(a2, 3) ^ a3);
                p[2] = (uint8_t)(a0 ^ a1 ^ gmul(a2, 2) ^ gmul(a3, 3));
                p[3] = (uint8_t)(gmul(a0, 3) ^ a1 ^ a2 ^ gmul(a3, 2));
            }
        for (int i = 0; i < 16; i++) s[i] ^= rk[16 * r + i];
    }
    memcpy(out, s, 16);
}
void aes128_ctr(const uint8_t key[16], const uint8_t iv[16], const uint8_t *in, size_t n, uint8_t *out)
{
    uint8_t rk[176], ctr[16], ks[16]; uint8_t rcon = 1;
    aes_init();
    memcpy(rk, key, 16);
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4]; memcpy(t, rk + i - 4, 4);
        if (i % 16 == 0) {
            uint8_t u = t[0]; t[0] = (uint8_t)(aes_sbox[t[1]] ^ rcon); t[1] = aes_sbox[t[2]]; t[2] = aes_sbox[t[3]]; t[3] = aes_sbox[u];
            rcon = gmul(rcon, 2);
        }
        for (int j = 0; j < 4; j++) rk[i + j] = rk[i - 16 + j] ^ t[j];
    }
    memcpy(ctr, iv, 16);
    for (size_t off = 0; off < n; off += 16) {
        size_t c = n - off > 16 ? 16 : n - off;
        aes128_block(rk, ctr, ks);
        for (size_t i = 0; i < c; i++) out[off + i] = in[off + i] ^ ks[i];
        for (int i = 15; i >= 0; i--) if (++ctr[i]) break;
    }
    sodium_memzero(rk, sizeof rk);
}
/* compact SHA-1 (not in libsodium) */
void sha1_buf(uint8_t out[20], const uint8_t *in, size_t n)
{
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint8_t blk[128]; size_t full = n / 64 * 64, rem = n - full;
    memcpy(blk, in + full, rem); blk[rem] = 0x80;
    size_t padlen = rem < 56 ? 64 : 128;
    memset(blk + rem + 1, 0, padlen - rem - 1);
    uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; i++) blk[padlen - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (size_t off = 0; off < full + padlen; off += 64) {
        const uint8_t *p = off < full ? in + off : blk + (off - full);
        uint32_t w[80];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
        for (int i = 16; i < 80; i++) { uint32_t x = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16]; w[i] = x << 1 | x >> 31; }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i];
            e = d; d = c; c = b << 30 | b >> 2; b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 5; i++) { out[4*i] = h[i] >> 24; out[4*i+1] = h[i] >> 16; out[4*i+2] = h[i] >> 8; out[4*i+3] = (uint8_t)h[i]; }
}
void aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
               const uint8_t *in, size_t n, uint8_t *out, uint8_t tag[16])
{
    unsigned long long tl = 16;
    crypto_aead_chacha20poly1305_ietf_encrypt_detached(out, tag, &tl, in, n, aad, aadlen, NULL, nonce, key);
}
int aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
              const uint8_t *in, size_t n, const uint8_t tag[16], uint8_t *out)
{
    return crypto_aead_chacha20poly1305_ietf_decrypt_detached(out, NULL, in, n, tag, aad, aadlen, nonce, key) == 0 ? 0 : -1;
}
int x25519_keypair_from(uint8_t pk[32], const uint8_t sk[32]) { return crypto_scalarmult_curve25519_base(pk, sk); }
int x25519_shared(uint8_t out[32], const uint8_t sk[32], const uint8_t peer_pk[32]) { return crypto_scalarmult_curve25519(out, sk, peer_pk) == 0 ? 0 : -1; }
void ed25519_from_seed(uint8_t pk[32], const uint8_t seed[32])
{
    uint8_t sk[64]; crypto_sign_seed_keypair(pk, sk, seed); sodium_memzero(sk, sizeof sk);
}
void ed25519_sign(uint8_t sig[64], const uint8_t *m, size_t n, const uint8_t seed[32])
{
    uint8_t pk[32], sk[64]; crypto_sign_seed_keypair(pk, sk, seed);
    crypto_sign_detached(sig, NULL, m, n, sk); sodium_memzero(sk, sizeof sk);
}
int ed25519_verify(const uint8_t sig[64], const uint8_t *m, size_t n, const uint8_t pk[32]) { return crypto_sign_verify_detached(sig, m, n, pk); }
void random_fill(uint8_t *p, size_t n) { randombytes_buf(p, n); }
