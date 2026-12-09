/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* CarPlay /auth-setup, accessory side: the MFi proof over the already encrypted control channel. Layout from LIVI (auth_setup.rs) and
   xcertplay (MfiSapAuthSetup.kt), which agree:
     request  (POST /auth-setup body): 1 byte version = 1, then the controller's 32-byte X25519 public key
     response: our 32-byte X25519 public key | u32 BE length | MFi certificate | u32 BE length | encrypted signature
   signature = the MFi chip's signature over digest(our public key | controller public key), digest = SHA-1 for an MFi chip of
   protocol major version 2 (this unit's chip: 20-byte challenges), SHA-256 otherwise; the signature is encrypted with AES-128-CTR,
   key = first 16 bytes of SHA-1("AES-KEY" | shared), iv = first 16 bytes of SHA-1("AES-IV" | shared), shared = X25519(our ephemeral
   secret, controller public key). No chip access here: the signer is an abstract interface, like the MFi hooks of pair.h.
   The "BAA" certificate variant of xcertplay (three fields, OPACK-wrapped intermediate) is not implemented. */
#ifndef PAIR_AUTHSETUP_H
#define PAIR_AUTHSETUP_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
typedef struct {
    void *ctx;
    int (*certificate)(void *ctx, uint8_t *cert, size_t cap, size_t *len);                               /* 0 ok */
    int (*sign)(void *ctx, const uint8_t *digest, size_t dlen, uint8_t *sig, size_t cap, size_t *slen);   /* 0 ok */
    int (*protocol_major)(void *ctx);                                                                      /* 2 or 3 */
} auth_setup_signer;
enum { AUTHSETUP_OK = 0, AUTHSETUP_E_REQUEST = -1, AUTHSETUP_E_SIGNER = -2, AUTHSETUP_E_SPACE = -3, AUTHSETUP_E_KEY = -4 };
/* eph_sk: the ephemeral secret (32 random bytes from the caller). Writes the response body to out. */
int auth_setup_respond(const auth_setup_signer *sg, const uint8_t eph_sk[32], const uint8_t *req, size_t reqlen, uint8_t *out, size_t cap,
                       size_t *outlen);
#endif
