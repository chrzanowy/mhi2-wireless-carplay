/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bn.h"
#include <string.h>

void bn_from_bytes(bn_t *r, const uint8_t *b, size_t len)
{
    memset(r, 0, sizeof *r);
    for (size_t i = 0; i < len && i < BN_LIMBS * 4; i++)
        r->w[i / 4] |= (uint32_t)b[len - 1 - i] << (8 * (i % 4));
}
void bn_to_bytes(const bn_t *a, uint8_t *out)
{
    for (int i = 0; i < BN_LIMBS * 4; i++) out[BN_LIMBS * 4 - 1 - i] = (uint8_t)(a->w[i / 4] >> (8 * (i % 4)));
}
size_t bn_to_min_bytes(const bn_t *a, uint8_t *out)
{
    uint8_t t[BN_LIMBS * 4]; size_t i = 0;
    bn_to_bytes(a, t);
    while (i < sizeof t && t[i] == 0) i++;
    memcpy(out, t + i, sizeof t - i);
    return sizeof t - i;
}
int bn_is_zero(const bn_t *a)
{
    uint32_t v = 0;
    for (int i = 0; i < BN_LIMBS; i++) v |= a->w[i];
    return v == 0;
}
int bn_cmp(const bn_t *a, const bn_t *b)
{
    for (int i = BN_LIMBS - 1; i >= 0; i--) {
        if (a->w[i] != b->w[i]) return a->w[i] > b->w[i] ? 1 : -1;
    }
    return 0;
}
static uint32_t sub_n(bn_t *r, const bn_t *a, const bn_t *b)     /* returns borrow */
{
    uint64_t br = 0;
    for (int i = 0; i < BN_LIMBS; i++) {
        uint64_t d = (uint64_t)a->w[i] - b->w[i] - br;
        r->w[i] = (uint32_t)d; br = (d >> 63) & 1;
    }
    return (uint32_t)br;
}
static uint32_t add_n(bn_t *r, const bn_t *a, const bn_t *b)     /* returns carry */
{
    uint64_t c = 0;
    for (int i = 0; i < BN_LIMBS; i++) {
        uint64_t s = (uint64_t)a->w[i] + b->w[i] + c;
        r->w[i] = (uint32_t)s; c = s >> 32;
    }
    return (uint32_t)c;
}
void bn_mod_reduce(const bn_mod *m, bn_t *a)
{
    if (bn_cmp(a, &m->n) >= 0) sub_n(a, a, &m->n);
}
void bn_mod_add(const bn_mod *m, bn_t *r, const bn_t *a, const bn_t *b)
{
    uint32_t c = add_n(r, a, b);
    if (c || bn_cmp(r, &m->n) >= 0) sub_n(r, r, &m->n);
}
void bn_mod_sub(const bn_mod *m, bn_t *r, const bn_t *a, const bn_t *b)
{
    if (sub_n(r, a, b)) add_n(r, r, &m->n);
}
/* r = a*b*R^-1 mod n (CIOS) */
static void montmul(const bn_mod *m, bn_t *r, const bn_t *a, const bn_t *b)
{
    uint32_t t[BN_LIMBS + 2];
    memset(t, 0, sizeof t);
    for (int i = 0; i < BN_LIMBS; i++) {
        uint64_t c = 0;
        for (int j = 0; j < BN_LIMBS; j++) {
            uint64_t s = (uint64_t)t[j] + (uint64_t)a->w[j] * b->w[i] + c;
            t[j] = (uint32_t)s; c = s >> 32;
        }
        uint64_t s = (uint64_t)t[BN_LIMBS] + c;
        t[BN_LIMBS] = (uint32_t)s; t[BN_LIMBS + 1] = (uint32_t)(s >> 32);
        uint32_t u = t[0] * m->n0inv;
        c = ((uint64_t)t[0] + (uint64_t)u * m->n.w[0]) >> 32;
        for (int j = 1; j < BN_LIMBS; j++) {
            s = (uint64_t)t[j] + (uint64_t)u * m->n.w[j] + c;
            t[j - 1] = (uint32_t)s; c = s >> 32;
        }
        s = (uint64_t)t[BN_LIMBS] + c;
        t[BN_LIMBS - 1] = (uint32_t)s;
        t[BN_LIMBS] = t[BN_LIMBS + 1] + (uint32_t)(s >> 32);
    }
    bn_t res;
    memcpy(res.w, t, sizeof res.w);
    if (t[BN_LIMBS] || bn_cmp(&res, &m->n) >= 0) sub_n(&res, &res, &m->n);
    *r = res;
}
void bn_mod_init(bn_mod *m, const uint8_t *n384)
{
    bn_from_bytes(&m->n, n384, 384);
    uint32_t inv = 1;                           /* Newton: inv = n^-1 mod 2^32 */
    for (int i = 0; i < 5; i++) inv *= 2 - m->n.w[0] * inv;
    m->n0inv = (uint32_t)(0u - inv);
    bn_t x; memset(&x, 0, sizeof x); x.w[0] = 1;
    for (int i = 0; i < 2 * BN_LIMBS * 32; i++) {   /* x = 2^(2*3072) mod n by doubling */
        uint32_t c = 0;
        for (int j = 0; j < BN_LIMBS; j++) { uint32_t nc = x.w[j] >> 31; x.w[j] = (x.w[j] << 1) | c; c = nc; }
        if (c || bn_cmp(&x, &m->n) >= 0) sub_n(&x, &x, &m->n);
    }
    m->r2 = x;
}
void bn_mod_mul(const bn_mod *m, bn_t *r, const bn_t *a, const bn_t *b)
{
    bn_t t; montmul(m, &t, a, b); montmul(m, r, &t, &m->r2);
}
void bn_mod_exp(const bn_mod *m, bn_t *r, const bn_t *base, const uint8_t *e, size_t elen)
{
    bn_t bm, acc, one;
    memset(&one, 0, sizeof one); one.w[0] = 1;
    montmul(m, &bm, base, &m->r2);              /* base in Montgomery form */
    montmul(m, &acc, &one, &m->r2);             /* 1 in Montgomery form */
    for (size_t i = 0; i < elen; i++)
        for (int k = 7; k >= 0; k--) {
            montmul(m, &acc, &acc, &acc);
            if ((e[i] >> k) & 1) montmul(m, &acc, &acc, &bm);
        }
    montmul(m, r, &acc, &one);                  /* leave Montgomery form */
}
