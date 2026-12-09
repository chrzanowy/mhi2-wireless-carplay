/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Accessory (receiver) side of HomeKit-style pairing as an iPhone drives it over HTTP POST /pair-setup and /pair-verify.
   Pure state machines on TLV8 bodies: no sockets, no files. The caller relays one request body at a time. */
#ifndef PAIR_PAIR_H
#define PAIR_PAIR_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#include "srp.h"
#define PAIR_ID_MAX 64
#define PAIR_MFI_CERT_MAX 1280                  /* MFi certificate (908 bytes on this unit's chip, 945 on the Carlinkit adapter) */
enum { PAIR_ERR_NONE = 0, PAIR_ERR_UNKNOWN = 1, PAIR_ERR_AUTH = 2, PAIR_ERR_BACKOFF = 3, PAIR_ERR_MAXPEERS = 4, PAIR_ERR_MAXTRIES = 5,
       PAIR_ERR_UNAVAILABLE = 6, PAIR_ERR_BUSY = 7 };
enum { PAIR_METHOD_SETUP = 0, PAIR_METHOD_SETUP_MFI = 1 };
#define PAIR_FLAG_TRANSIENT 0x10
/* Return codes of the step functions: 0 = a reply was produced (it may carry a protocol Error TLV, see *failed), < 0 = caller error. */
enum { PAIR_OK = 0, PAIR_E_PARAM = -1, PAIR_E_STATE = -2, PAIR_E_TLV = -3, PAIR_E_SPACE = -4, PAIR_E_CRYPTO = -5 };

typedef struct {
    uint8_t id[PAIR_ID_MAX]; size_t idlen;      /* accessory pairing identifier as sent on the wire (ASCII, e.g. a UUID) */
    uint8_t ltsk_seed[32];                      /* Ed25519 long-term secret (seed) */
    uint8_t ltpk[32];                           /* derived by pair_identity_set */
} pair_identity;
void pair_identity_set(pair_identity *id, const char *ident, const uint8_t seed[32]);

typedef struct {
    void *ctx;
    int (*find_peer)(void *ctx, const uint8_t *id, size_t idlen, uint8_t pk[32]);        /* 0 found */
    /* 0 saved; -PAIR_ERR_MAXPEERS / -PAIR_ERR_AUTH choose that Error TLV in M6, any other non-zero value Error Unknown */
    int (*save_peer)(void *ctx, const uint8_t *id, size_t idlen, const uint8_t pk[32]);
    /* optional MFi coprocessor (method 1): sign a 20-byte digest / copy the certificate. NULL = method 1 refused (Error Unavailable).
       Method 1 puts the chip's certificate and signature into M4 (EncryptedData, nonce "PS-Msg04"); M6 is the same as for method 0. */
    int (*mfi_sign)(void *ctx, const uint8_t *digest, size_t dlen, uint8_t *sig, size_t cap, size_t *siglen);
    int (*mfi_cert)(void *ctx, uint8_t *cert, size_t cap, size_t *certlen);
    void (*rng)(uint8_t *p, size_t n);          /* NULL = library random; tests inject fixed values */
} pair_hooks;

/* ---- pair-setup ---- */
typedef struct {
    int state;                                  /* 0 idle, 2 after M2, 4 after M4, 6 done */
    int method; uint8_t flags;
    const pair_identity *id; const pair_hooks *hk;
    uint8_t code[16]; size_t codelen;           /* the setup code, ASCII (default "3939") */
    srp_server srp;
    uint8_t shared[64]; int have_shared;        /* SRP session key K after M3 */
    uint8_t m5_key[32];
} pair_setup;
void pair_setup_init(pair_setup *s, const pair_identity *id, const pair_hooks *hk, const char *code);
int  pair_setup_step(pair_setup *s, const uint8_t *in, size_t inlen, uint8_t *out, size_t cap, size_t *outlen, int *done, int *failed);
/* Transient flavour (Flags 0x10 in M1): done after M4, nothing stored, s->shared is the secret for pair_derive_channel_keys. */

/* ---- pair-verify ---- */
typedef struct {
    int state;                                  /* 0 idle, 2 after M2, 4 done */
    const pair_identity *id; const pair_hooks *hk;
    uint8_t eph_sk[32], eph_pk[32], peer_eph_pk[32], shared[32], enc_key[32];
    uint8_t peer_id[PAIR_ID_MAX]; size_t peer_idlen;
} pair_verify;
void pair_verify_init(pair_verify *v, const pair_identity *id, const pair_hooks *hk);
int  pair_verify_step(pair_verify *v, const uint8_t *in, size_t inlen, uint8_t *out, size_t cap, size_t *outlen, int *done, int *failed);

/* ---- channel keys: HKDF-SHA512(ikm = shared secret, salt, info) ---- */
/* Names as in the sources cited in the report. `role_server`: the accessory's read key is the controller's write key. */
typedef struct { uint8_t read_key[32]; uint8_t write_key[32]; } pair_channel_keys;   /* read = decrypts what the phone sends */
int pair_derive_control_keys(const uint8_t *secret, size_t slen, pair_channel_keys *k);
int pair_derive_events_keys(const uint8_t *secret, size_t slen, pair_channel_keys *k);
int pair_derive_datastream_keys(const uint8_t *secret, size_t slen, uint64_t seed, pair_channel_keys *k);
#endif
