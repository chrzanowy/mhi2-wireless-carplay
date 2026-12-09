/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SRP-6a, 3072-bit group (RFC 5054, g = 5), SHA-512, as used by HomeKit-style pair-setup (username "Pair-Setup").
   Conventions (HAP / pysrp style): k and u hash the 384-byte padded values; x and S use minimal-length
   big-endian values, A and B inside M1/M2 are padded to 384 bytes (LIVI and xcertplay); K = SHA-512(S) (64 bytes); M1 = H(H(N) xor H(g) | H(I) | s | A | B | K); M2 = H(A | M1 | K). */
#ifndef PAIR_SRP_H
#define PAIR_SRP_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#include "bn.h"
typedef struct {
    bn_t v, b, B, A; uint8_t Bpad[384]; uint8_t salt[16]; uint8_t K[64]; uint8_t M1[64]; uint8_t M2[64]; int ok;
} srp_server;
typedef struct { bn_t a, A; uint8_t Apad[384]; uint8_t K[64]; uint8_t M1[64]; uint8_t M2[64]; } srp_client;
void srp_init(void);   /* builds the group context once (not thread safe, call at start) */
int  srp_server_start(srp_server *s, const char *user, const uint8_t *pw, size_t pwlen, const uint8_t salt[16], const uint8_t b[32]);
/* A: 384 bytes, M1: client proof. 0 = proof correct (s->K, s->M2 valid), -1 = invalid A (0 mod N), -2 = wrong proof */
int  srp_server_finish(srp_server *s, const uint8_t A[384], const uint8_t M1[64]);
int  srp_client_start(srp_client *c, const uint8_t a[32]);
int  srp_client_finish(srp_client *c, const char *user, const uint8_t *pw, size_t pwlen, const uint8_t salt[16], const uint8_t B[384]);
#endif
