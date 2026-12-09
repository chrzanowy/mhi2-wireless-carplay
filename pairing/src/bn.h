/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Fixed-size 3072-bit modular arithmetic for SRP (Montgomery, 32-bit limbs). Not constant time: the SRP password here is a fixed,
   public setup code and the exponents are per-session, see docs in README. */
#ifndef PAIR_BN_H
#define PAIR_BN_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#define BN_LIMBS 96
typedef struct { uint32_t w[BN_LIMBS]; } bn_t;     /* little-endian limbs */
typedef struct { bn_t n, r2; uint32_t n0inv; } bn_mod;
void bn_from_bytes(bn_t *r, const uint8_t *b, size_t len);          /* big-endian, len <= 384 */
void bn_to_bytes(const bn_t *a, uint8_t *out);                      /* 384 bytes, zero padded */
size_t bn_to_min_bytes(const bn_t *a, uint8_t *out);                /* no leading zeros; returns length (0 for zero) */
int  bn_is_zero(const bn_t *a);
int  bn_cmp(const bn_t *a, const bn_t *b);
void bn_mod_init(bn_mod *m, const uint8_t *n384);
void bn_mod_reduce(const bn_mod *m, bn_t *a);                       /* a < 2^3072: one conditional subtraction */
void bn_mod_mul(const bn_mod *m, bn_t *r, const bn_t *a, const bn_t *b);
void bn_mod_add(const bn_mod *m, bn_t *r, const bn_t *a, const bn_t *b);
void bn_mod_sub(const bn_mod *m, bn_t *r, const bn_t *a, const bn_t *b);
void bn_mod_exp(const bn_mod *m, bn_t *r, const bn_t *base, const uint8_t *e, size_t elen);  /* e big-endian */
#endif
