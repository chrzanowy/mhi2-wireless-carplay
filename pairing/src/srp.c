/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "srp.h"
#include "srp_group.h"
#include "pcrypto.h"
#include <string.h>

static bn_mod G_N; static bn_t G_g, G_k; static int G_ready;
static uint8_t G_hN_xor_hg[64], G_Nmin[384]; 

static void H2(uint8_t out[64], const uint8_t *a, size_t al, const uint8_t *b, size_t bl)
{ const uint8_t *p[2] = {a, b}; size_t l[2] = {al, bl}; sha512_n(out, p, l, 2); }

void srp_init(void)
{
    if (G_ready) return;
    bn_mod_init(&G_N, SRP_N3072);
    memset(&G_g, 0, sizeof G_g); G_g.w[0] = SRP_G3072;
    uint8_t gpad[384]; memset(gpad, 0, 384); gpad[383] = SRP_G3072;
    uint8_t kh[64]; H2(kh, SRP_N3072, 384, gpad, 384);
    bn_from_bytes(&G_k, kh, 64);
    uint8_t hN[64], hg[64]; uint8_t one = SRP_G3072;
    const uint8_t *p1[1] = {SRP_N3072}; size_t l1[1] = {384}; sha512_n(hN, p1, l1, 1);
    const uint8_t *p2[1] = {&one}; size_t l2[1] = {1}; sha512_n(hg, p2, l2, 1);
    for (int i = 0; i < 64; i++) G_hN_xor_hg[i] = hN[i] ^ hg[i];
    G_ready = 1; (void)G_Nmin;
}
/* x = H(salt | H(user ":" pw)) */
static void calc_x(bn_t *x, const char *user, const uint8_t *pw, size_t pwlen, const uint8_t salt[16])
{
    uint8_t inner[64], xh[64]; size_t ul = strlen(user);
    const uint8_t *p[3] = {(const uint8_t *)user, (const uint8_t *)":", pw}; size_t l[3] = {ul, 1, pwlen};
    sha512_n(inner, p, l, 3);
    H2(xh, salt, 16, inner, 64);
    bn_from_bytes(x, xh, 64);
}
static void calc_u(bn_t *u, const uint8_t Apad[384], const uint8_t Bpad[384])
{ uint8_t h[64]; H2(h, Apad, 384, Bpad, 384); bn_from_bytes(u, h, 64); }

static void calc_M(uint8_t M1[64], uint8_t M2[64], const char *user, const uint8_t salt[16], const bn_t *A, const bn_t *B, const uint8_t K[64])
{
    /* A and B enter the proofs left-padded to 384 bytes: LIVI (srp.rs verify) and xcertplay (Srp6a.kt verify) agree on that. The
       minimal-length form of RFC 2945 differs only when A or B starts with a zero byte (about 1 in 128 handshakes). */
    uint8_t hI[64], Am[384], Bm[384]; size_t Al = 384, Bl = 384;
    bn_to_bytes(A, Am); bn_to_bytes(B, Bm);
    const uint8_t *pi[1] = {(const uint8_t *)user}; size_t li[1] = {strlen(user)}; sha512_n(hI, pi, li, 1);
    const uint8_t *p[6] = {G_hN_xor_hg, hI, salt, Am, Bm, K}; size_t l[6] = {64, 64, 16, Al, Bl, 64};
    sha512_n(M1, p, l, 6);
    const uint8_t *q[3] = {Am, M1, K}; size_t m[3] = {Al, 64, 64};
    sha512_n(M2, q, m, 3);
}
static void calc_K(uint8_t K[64], const bn_t *S)
{ uint8_t Sm[384]; size_t n = bn_to_min_bytes(S, Sm); const uint8_t *p[1] = {Sm}; size_t l[1] = {n}; sha512_n(K, p, l, 1); }

int srp_server_start(srp_server *s, const char *user, const uint8_t *pw, size_t pwlen, const uint8_t salt[16], const uint8_t b[32])
{
    bn_t x, gb, kv;
    memset(s, 0, sizeof *s);
    memcpy(s->salt, salt, 16);
    calc_x(&x, user, pw, pwlen, salt);
    uint8_t xb[384]; bn_to_bytes(&x, xb);
    bn_mod_exp(&G_N, &s->v, &G_g, xb + 320, 64);   /* x is a 512-bit hash */
    bn_from_bytes(&s->b, b, 32);
    bn_mod_exp(&G_N, &gb, &G_g, b, 32);
    bn_mod_mul(&G_N, &kv, &G_k, &s->v);
    bn_mod_add(&G_N, &s->B, &kv, &gb);
    bn_to_bytes(&s->B, s->Bpad);
    return 0;
}
int srp_server_finish(srp_server *s, const uint8_t A[384], const uint8_t M1[64])
{
    bn_t u, vu, t, S;
    bn_from_bytes(&s->A, A, 384);
    bn_mod_reduce(&G_N, &s->A);
    if (bn_is_zero(&s->A)) return -1;
    calc_u(&u, A, s->Bpad);
    uint8_t ub[64]; for (int i = 0; i < 64; i++) ub[i] = 0;
    { uint8_t full[384]; bn_to_bytes(&u, full); memcpy(ub, full + 384 - 64, 64); }
    bn_mod_exp(&G_N, &vu, &s->v, ub, 64);
    bn_mod_mul(&G_N, &t, &s->A, &vu);
    uint8_t bb[32]; { uint8_t full[384]; bn_to_bytes(&s->b, full); memcpy(bb, full + 384 - 32, 32); }
    bn_mod_exp(&G_N, &S, &t, bb, 32);
    calc_K(s->K, &S);
    /* the proof is computed over the A as the client sent it, reduced (a value >= N would be reduced identically by a client) */
    calc_M(s->M1, s->M2, "Pair-Setup", s->salt, &s->A, &s->B, s->K);
    uint8_t d = 0; for (int i = 0; i < 64; i++) d |= s->M1[i] ^ M1[i];
    s->ok = (d == 0);
    return s->ok ? 0 : -2;
}
int srp_client_start(srp_client *c, const uint8_t a[32])
{
    memset(c, 0, sizeof *c);
    bn_from_bytes(&c->a, a, 32);
    bn_mod_exp(&G_N, &c->A, &G_g, a, 32);
    bn_to_bytes(&c->A, c->Apad);
    return 0;
}
int srp_client_finish(srp_client *c, const char *user, const uint8_t *pw, size_t pwlen, const uint8_t salt[16], const uint8_t B[384])
{
    bn_t Bn, x, v, kv, t, u, S, t1, t2;
    bn_from_bytes(&Bn, B, 384); bn_mod_reduce(&G_N, &Bn);
    if (bn_is_zero(&Bn)) return -1;
    calc_x(&x, user, pw, pwlen, salt);
    uint8_t xb[384]; bn_to_bytes(&x, xb);
    bn_mod_exp(&G_N, &v, &G_g, xb + 320, 64);
    bn_mod_mul(&G_N, &kv, &G_k, &v);
    bn_mod_sub(&G_N, &t, &Bn, &kv);                     /* B - k*g^x */
    calc_u(&u, c->Apad, B);
    uint8_t ub[384], ab[384]; bn_to_bytes(&u, ub); bn_to_bytes(&c->a, ab);
    /* S = t^(a + u*x) = t^a * (t^x)^u */
    bn_mod_exp(&G_N, &t1, &t, ab + 384 - 32, 32);
    bn_t tx; bn_mod_exp(&G_N, &tx, &t, xb + 384 - 64, 64);
    bn_mod_exp(&G_N, &t2, &tx, ub + 384 - 64, 64);
    bn_mod_mul(&G_N, &S, &t1, &t2);
    calc_K(c->K, &S);
    calc_M(c->M1, c->M2, user, salt, &c->A, &Bn, c->K);
    return 0;
}
