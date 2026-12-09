/* SPDX-License-Identifier: GPL-3.0-or-later
 * iAP2 authentication exchange. See iap2_auth.h. */
#include "iap2_auth.h"

#include <string.h>

void iap2_auth_init(iap2_auth *a, const iap2_signer *s, unsigned expect_challenge_len)
{
    memset(a, 0, sizeof *a);
    a->signer = *s;
    a->expect_challenge_len = expect_challenge_len;
}

iap2_auth_result iap2_auth_handle(iap2_auth *a, const iap2_msg_view *m, uint8_t *out, size_t cap, size_t *out_len)
{
    iap2_wr w;
    int n;
    *out_len = 0;
    switch (m->id) {
    case IAP2_ID_REQUEST_AUTH_CERTIFICATE: {
        uint8_t cert[IAP2_AUTH_CERT_MAX];
        size_t clen = 0;
        if (!a->signer.get_certificate || a->signer.get_certificate(a->signer.ctx, cert, sizeof cert, &clen) || clen == 0 ||
            clen > sizeof cert) {
            a->state = IAP2_AUTH_FAILED;
            return IAP2_AUTH_ERROR;
        }
        iap2_wr_init(&w, out, cap);
        iap2_wr_msg_begin(&w, IAP2_ID_AUTH_CERTIFICATE);
        iap2_wr_param(&w, 0, cert, clen);
        if ((n = iap2_wr_msg_end(&w)) < 0) {
            a->state = IAP2_AUTH_FAILED;
            return IAP2_AUTH_ERROR;
        }
        *out_len = (size_t)n;
        a->state = IAP2_AUTH_CERT_SENT;
        a->n_cert++;
        return IAP2_AUTH_REPLY;
    }
    case IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE: {
        iap2_param ch;
        uint8_t sig[IAP2_AUTH_SIG_MAX];
        size_t slen = 0;
        if (iap2_param_find(m->params, m->params_len, 0, &ch) != 1 || ch.len == 0 ||
            (a->expect_challenge_len && ch.len != a->expect_challenge_len)) {
            a->state = IAP2_AUTH_FAILED;
            return IAP2_AUTH_ERROR;
        }
        if (!a->signer.sign || a->signer.sign(a->signer.ctx, ch.data, ch.len, sig, sizeof sig, &slen) || slen == 0 ||
            slen > sizeof sig) {
            a->state = IAP2_AUTH_FAILED;
            return IAP2_AUTH_ERROR;
        }
        iap2_wr_init(&w, out, cap);
        iap2_wr_msg_begin(&w, IAP2_ID_AUTH_RESPONSE);
        iap2_wr_param(&w, 0, sig, slen);
        if ((n = iap2_wr_msg_end(&w)) < 0) {
            a->state = IAP2_AUTH_FAILED;
            return IAP2_AUTH_ERROR;
        }
        *out_len = (size_t)n;
        a->state = IAP2_AUTH_RESPONSE_SENT;
        a->n_resp++;
        return IAP2_AUTH_REPLY;
    }
    case IAP2_ID_AUTH_SUCCEEDED:
        a->state = IAP2_AUTH_SUCCEEDED;
        return IAP2_AUTH_DONE_OK;
    case IAP2_ID_AUTH_FAILED:
        a->state = IAP2_AUTH_FAILED;
        return IAP2_AUTH_DONE_FAIL;
    default:
        return IAP2_AUTH_NOT_MINE;
    }
}
