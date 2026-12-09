/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
#include "authsetup.h"
#include "pcrypto.h"
#include <string.h>

static void put_u32(uint8_t *p, size_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

int auth_setup_respond(const auth_setup_signer *sg, const uint8_t eph_sk[32], const uint8_t *req, size_t reqlen, uint8_t *out, size_t cap,
                       size_t *outlen)
{
    uint8_t ours[32], shared[32], buf[7 + 32], k20[20], iv20[20], dig[32], sig[256], enc[256], cert[2048];
    size_t cl = 0, sl = 0, dl;
    *outlen = 0;
    if (reqlen != 33 || req[0] != 1) return AUTHSETUP_E_REQUEST;
    if (!sg || !sg->certificate || !sg->sign || !sg->protocol_major) return AUTHSETUP_E_SIGNER;
    if (x25519_keypair_from(ours, eph_sk) != 0 || x25519_shared(shared, eph_sk, req + 1) != 0) return AUTHSETUP_E_KEY;
    memcpy(buf, "AES-KEY", 7); memcpy(buf + 7, shared, 32); sha1_buf(k20, buf, 39);
    memcpy(buf, "AES-IV", 6); memcpy(buf + 6, shared, 32); sha1_buf(iv20, buf, 38);
    {   /* digest over our public key | the controller's public key */
        uint8_t both[64]; memcpy(both, ours, 32); memcpy(both + 32, req + 1, 32);
        if (sg->protocol_major(sg->ctx) == 2) { sha1_buf(dig, both, 64); dl = 20; }
        else { const uint8_t *p[1] = {both}; size_t l[1] = {64}; sha256_buf(dig, p, l, 1); dl = 32; }
    }
    if (sg->certificate(sg->ctx, cert, sizeof cert, &cl) != 0 || cl == 0 || cl > sizeof cert) return AUTHSETUP_E_SIGNER;
    if (sg->sign(sg->ctx, dig, dl, sig, sizeof sig, &sl) != 0 || sl == 0 || sl > sizeof sig) return AUTHSETUP_E_SIGNER;
    if (cap < 32 + 4 + cl + 4 + sl) return AUTHSETUP_E_SPACE;
    aes128_ctr(k20, iv20, sig, sl, enc);
    memcpy(out, ours, 32);
    put_u32(out + 32, cl); memcpy(out + 36, cert, cl);
    put_u32(out + 36 + cl, sl); memcpy(out + 40 + cl, enc, sl);
    *outlen = 40 + cl + sl;
    return AUTHSETUP_OK;
}
