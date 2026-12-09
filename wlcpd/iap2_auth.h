/* SPDX-License-Identifier: GPL-3.0-or-later
 * MFi authentication on the accessory side of iAP2 (messages 0xAA00..0xAA05), independent of where the certificate and the
 * signature come from: a "signer" supplies them (the real one talks to the coprocessor, tests use a fake).
 *
 * Flow (verified in the driver ipod-drvr-iap2.so and its USB log):
 *   phone: RequestAuthenticationCertificate (AA00)  -> accessory: AuthenticationCertificate (AA01, param 0 = certificate)
 *   phone: RequestAuthenticationChallengeResponse (AA02, param 0 = challenge) -> accessory: AuthenticationResponse (AA03,
 *          param 0 = signature)
 *   phone: AuthenticationSucceeded (AA05) or AuthenticationFailed (AA04), no parameters. */
#ifndef IAP2_AUTH_H
#define IAP2_AUTH_H

#include <stddef.h>
#include <stdint.h>

#include "iap2_msg.h"

typedef struct {
    void *ctx;
    /* Write the certificate (DER, 908 bytes on this unit) into buf. 0 = ok. */
    int (*get_certificate)(void *ctx, uint8_t *buf, size_t cap, size_t *len);
    /* Sign a challenge (20 bytes on this unit's chip). 0 = ok. */
    int (*sign)(void *ctx, const uint8_t *challenge, size_t clen, uint8_t *sig, size_t cap, size_t *slen);
} iap2_signer;

typedef enum { IAP2_AUTH_IDLE = 0, IAP2_AUTH_CERT_SENT, IAP2_AUTH_RESPONSE_SENT, IAP2_AUTH_SUCCEEDED, IAP2_AUTH_FAILED } iap2_auth_state;

typedef enum {
    IAP2_AUTH_NOT_MINE = 0, /* not an authentication message, nothing done */
    IAP2_AUTH_REPLY,        /* *out_len bytes of reply message are in out */
    IAP2_AUTH_DONE_OK,      /* AuthenticationSucceeded received */
    IAP2_AUTH_DONE_FAIL,    /* AuthenticationFailed received */
    IAP2_AUTH_ERROR         /* malformed request or signer failure (state FAILED, no reply) */
} iap2_auth_result;

#define IAP2_AUTH_CERT_MAX 2048 /* the unit's driver caches up to 0x800 */
#define IAP2_AUTH_SIG_MAX 256

typedef struct {
    iap2_signer signer;
    iap2_auth_state state;
    unsigned expect_challenge_len; /* 0 = any; the chip generation of this unit needs 20 */
    unsigned n_cert, n_resp;
} iap2_auth;

void iap2_auth_init(iap2_auth *a, const iap2_signer *s, unsigned expect_challenge_len);
/* Handle one parsed control message. out/cap receive a reply when IAP2_AUTH_REPLY is returned. */
iap2_auth_result iap2_auth_handle(iap2_auth *a, const iap2_msg_view *m, uint8_t *out, size_t cap, size_t *out_len);

#endif
