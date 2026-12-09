/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pair.h"
#include "tlv8.h"
#include "pcrypto.h"
#include <stdio.h>
#include <string.h>

static void rnd(const pair_hooks *hk, uint8_t *p, size_t n) { if (hk && hk->rng) hk->rng(p, n); else random_fill(p, n); }
static void wipe(void *p, size_t n) { volatile uint8_t *q = p; while (n--) *q++ = 0; }
#define S(x) (x), (sizeof(x) - 1)

void pair_identity_set(pair_identity *id, const char *ident, const uint8_t seed[32])
{
    memset(id, 0, sizeof *id);
    id->idlen = strlen(ident) > PAIR_ID_MAX ? PAIR_ID_MAX : strlen(ident);
    memcpy(id->id, ident, id->idlen);
    memcpy(id->ltsk_seed, seed, 32);
    ed25519_from_seed(id->ltpk, seed);
}
static int err_reply(uint8_t *out, size_t cap, size_t *outlen, int state, int err)
{
    tlv_w w; tlv_w_init(&w, out, cap);
    tlv_put_u8(&w, TLV_STATE, (uint8_t)state);
    tlv_put_u8(&w, TLV_ERROR, (uint8_t)err);
    if (w.overflow) return PAIR_E_SPACE;
    *outlen = w.len; return PAIR_OK;
}
static void nonce12(uint8_t n[12], const char *tag8) { memset(n, 0, 4); memcpy(n + 4, tag8, 8); }

/* seal/open "EncryptedData": ciphertext || tag */
static int seal_blob(const uint8_t key[32], const char *tag8, const uint8_t *pt, size_t n, uint8_t *out)
{
    uint8_t nc[12]; nonce12(nc, tag8);
    aead_seal(key, nc, NULL, 0, pt, n, out, out + n);
    return 0;
}
static int open_blob(const uint8_t key[32], const char *tag8, const uint8_t *in, size_t n, uint8_t *pt)
{
    uint8_t nc[12]; if (n < 16) return -1;
    nonce12(nc, tag8);
    return aead_open(key, nc, NULL, 0, in, n - 16, in + n - 16, pt);
}

void pair_setup_init(pair_setup *s, const pair_identity *id, const pair_hooks *hk, const char *code)
{
    memset(s, 0, sizeof *s);
    s->id = id; s->hk = hk;
    s->codelen = strlen(code) > sizeof s->code ? sizeof s->code : strlen(code);
    memcpy(s->code, code, s->codelen);
    srp_init();
}
static void setup_reset(pair_setup *s) { s->state = 0; wipe(&s->srp, sizeof s->srp); wipe(s->m5_key, 32); }

int pair_setup_step(pair_setup *s, const uint8_t *in, size_t inlen, uint8_t *out, size_t cap, size_t *outlen, int *done, int *failed)
{
    uint8_t st = 0; size_t l;
    *done = 0; *failed = 0; *outlen = 0;
    if (tlv_get(in, inlen, TLV_STATE, &st, 1, &l) != 0 || l != 1) return PAIR_E_TLV;

    if (st == 1) {                                                   /* M1 -> M2 */
        uint8_t m = 0, fl[4] = {0}; size_t fl_n = 0;
        if (tlv_get(in, inlen, TLV_METHOD, &m, 1, &l) != 0) m = 0;
        if (tlv_get(in, inlen, TLV_FLAGS, fl, 4, &fl_n) != 0) fl_n = 0;
        setup_reset(s);
        s->method = m; s->flags = fl_n ? fl[0] : 0;                  /* flags little-endian: low byte first */
        if (m > PAIR_METHOD_SETUP_MFI || (m == PAIR_METHOD_SETUP_MFI && !(s->hk && s->hk->mfi_sign && s->hk->mfi_cert))) {
            *failed = 1; return err_reply(out, cap, outlen, 2, PAIR_ERR_UNAVAILABLE);
        }
        uint8_t salt[16], b[32];
        rnd(s->hk, salt, 16); rnd(s->hk, b, 32);
        srp_server_start(&s->srp, "Pair-Setup", s->code, s->codelen, salt, b);
        wipe(b, 32);
        tlv_w w; tlv_w_init(&w, out, cap);
        tlv_put_u8(&w, TLV_STATE, 2);
        tlv_put(&w, TLV_PUBLICKEY, s->srp.Bpad, 384);
        tlv_put(&w, TLV_SALT, salt, 16);
        if (w.overflow) return PAIR_E_SPACE;
        *outlen = w.len; s->state = 2; return PAIR_OK;
    }
    if (st == 3) {                                                   /* M3 -> M4 */
        uint8_t A[384], proof[64]; size_t al, pl;
        if (s->state != 2) return PAIR_E_STATE;
        if (tlv_get(in, inlen, TLV_PUBLICKEY, A, 384, &al) != 0 || al == 0 || tlv_get(in, inlen, TLV_PROOF, proof, 64, &pl) != 0 || pl != 64)
            return PAIR_E_TLV;
        uint8_t Apad[384]; memset(Apad, 0, 384); memcpy(Apad + 384 - al, A, al);
        int r = srp_server_finish(&s->srp, Apad, proof);
        if (r != 0) { setup_reset(s); *failed = 1; return err_reply(out, cap, outlen, 4, PAIR_ERR_AUTH); }
        memcpy(s->shared, s->srp.K, 64); s->have_shared = 1;
        tlv_w w; tlv_w_init(&w, out, cap);
        tlv_put_u8(&w, TLV_STATE, 4);
        tlv_put(&w, TLV_PROOF, s->srp.M2, 64);
        if (s->method == PAIR_METHOD_SETUP_MFI) {
            /* Method 1 (MFi): the chip's proof travels in M4 (luka-dev docs, AIRPLAY280_PAIRING_RECIPE.md "Pair-Setup", a receiver
               that paired with a real iPhone): challenge = HKDF-SHA512(K, "MFi-Pair-Setup-Salt", "MFi-Pair-Setup-Info", 32), the chip
               signs SHA-1(challenge); certificate (TLV 9) and signature (TLV 10) sealed with the Pair-Setup-Encrypt key, nonce
               "PS-Msg04". The order of the two sub-items is not documented: certificate first here. */
            uint8_t ek[32], mk[32], dg[20], sig[256], cert[PAIR_MFI_CERT_MAX], sub[PAIR_MFI_CERT_MAX + 256 + 16], enc[sizeof sub + 16];
            size_t sgl = 0, ctl = 0;
            hkdf_sha512(s->shared, 64, S("MFi-Pair-Setup-Salt"), S("MFi-Pair-Setup-Info"), mk, 32);
            sha1_buf(dg, mk, 32);
            if (s->hk->mfi_sign(s->hk->ctx, dg, 20, sig, sizeof sig, &sgl) != 0 || s->hk->mfi_cert(s->hk->ctx, cert, sizeof cert, &ctl) != 0)
            { setup_reset(s); *failed = 1; return err_reply(out, cap, outlen, 4, PAIR_ERR_UNAVAILABLE); }
            tlv_w sw; tlv_w_init(&sw, sub, sizeof sub);
            tlv_put(&sw, TLV_CERTIFICATE, cert, ctl);
            tlv_put(&sw, TLV_SIGNATURE, sig, sgl);
            if (sw.overflow) { setup_reset(s); return PAIR_E_SPACE; }
            hkdf_sha512(s->shared, 64, S("Pair-Setup-Encrypt-Salt"), S("Pair-Setup-Encrypt-Info"), ek, 32);
            seal_blob(ek, "PS-Msg04", sub, sw.len, enc);
            tlv_put(&w, TLV_ENCRYPTED, enc, sw.len + 16);
            wipe(ek, 32); wipe(mk, 32);
        }
        if (w.overflow) return PAIR_E_SPACE;
        *outlen = w.len;
        if (s->flags & PAIR_FLAG_TRANSIENT) { s->state = 6; *done = 1; } else s->state = 4;
        return PAIR_OK;
    }
    if (st == 5) {                                                   /* M5 -> M6 */
        if (s->state != 4) return PAIR_E_STATE;
        uint8_t key[32], x[32], blob[512], pt[512];
        size_t bl;
        if (tlv_get(in, inlen, TLV_ENCRYPTED, blob, sizeof blob, &bl) != 0 || bl < 16 || bl - 16 > sizeof pt) return PAIR_E_TLV;
        hkdf_sha512(s->shared, 64, S("Pair-Setup-Encrypt-Salt"), S("Pair-Setup-Encrypt-Info"), key, 32);
        if (open_blob(key, "PS-Msg05", blob, bl, pt) != 0) { setup_reset(s); *failed = 1; return err_reply(out, cap, outlen, 6, PAIR_ERR_AUTH); }
        size_t ptl = bl - 16, il, kl, sl;
        uint8_t cid[PAIR_ID_MAX], cpk[32], csig[64];
        if (tlv_get(pt, ptl, TLV_IDENTIFIER, cid, sizeof cid, &il) != 0 || il == 0 ||
            tlv_get(pt, ptl, TLV_PUBLICKEY, cpk, 32, &kl) != 0 || kl != 32 ||
            tlv_get(pt, ptl, TLV_SIGNATURE, csig, 64, &sl) != 0 || sl != 64) { setup_reset(s); *failed = 1; return err_reply(out, cap, outlen, 6, PAIR_ERR_AUTH); }
        hkdf_sha512(s->shared, 64, S("Pair-Setup-Controller-Sign-Salt"), S("Pair-Setup-Controller-Sign-Info"), x, 32);
        uint8_t info[32 + PAIR_ID_MAX + 32]; memcpy(info, x, 32); memcpy(info + 32, cid, il); memcpy(info + 32 + il, cpk, 32);
        if (ed25519_verify(csig, info, 32 + il + 32, cpk) != 0) { setup_reset(s); *failed = 1; return err_reply(out, cap, outlen, 6, PAIR_ERR_AUTH); }
        if (s->hk && s->hk->save_peer) {
            int sr = s->hk->save_peer(s->hk->ctx, cid, il, cpk);
            if (sr != 0) {
                setup_reset(s); wipe(key, 32); wipe(x, 32); *failed = 1;
                return err_reply(out, cap, outlen, 6, sr == -PAIR_ERR_MAXPEERS ? PAIR_ERR_MAXPEERS : sr == -PAIR_ERR_AUTH ? PAIR_ERR_AUTH : PAIR_ERR_UNKNOWN);
            }
        }
        /* accessory side */
        hkdf_sha512(s->shared, 64, S("Pair-Setup-Accessory-Sign-Salt"), S("Pair-Setup-Accessory-Sign-Info"), x, 32);
        uint8_t ainfo[32 + PAIR_ID_MAX + 32], asig[64];
        memcpy(ainfo, x, 32); memcpy(ainfo + 32, s->id->id, s->id->idlen); memcpy(ainfo + 32 + s->id->idlen, s->id->ltpk, 32);
        ed25519_sign(asig, ainfo, 32 + s->id->idlen + 32, s->id->ltsk_seed);
        uint8_t sub[256]; tlv_w w; tlv_w_init(&w, sub, sizeof sub);      /* M6 is the same for both methods (no MFi items) */
        tlv_put(&w, TLV_IDENTIFIER, s->id->id, s->id->idlen);
        tlv_put(&w, TLV_PUBLICKEY, s->id->ltpk, 32);
        tlv_put(&w, TLV_SIGNATURE, asig, 64);
        if (w.overflow) return PAIR_E_SPACE;
        uint8_t enc[256 + 16]; seal_blob(key, "PS-Msg06", sub, w.len, enc);
        tlv_w o; tlv_w_init(&o, out, cap);
        tlv_put_u8(&o, TLV_STATE, 6);
        tlv_put(&o, TLV_ENCRYPTED, enc, w.len + 16);
        if (o.overflow) return PAIR_E_SPACE;
        *outlen = o.len; s->state = 6; *done = 1;
        wipe(key, 32);
        return PAIR_OK;
    }
    return PAIR_E_STATE;
}

/* ---------------- pair-verify ---------------- */
void pair_verify_init(pair_verify *v, const pair_identity *id, const pair_hooks *hk)
{ memset(v, 0, sizeof *v); v->id = id; v->hk = hk; }

int pair_verify_step(pair_verify *v, const uint8_t *in, size_t inlen, uint8_t *out, size_t cap, size_t *outlen, int *done, int *failed)
{
    uint8_t st = 0; size_t l;
    *done = 0; *failed = 0; *outlen = 0;
    if (tlv_get(in, inlen, TLV_STATE, &st, 1, &l) != 0 || l != 1) return PAIR_E_TLV;
    if (st == 1) {                                                   /* M1 -> M2 */
        uint8_t cpk[32]; size_t kl;
        if (tlv_get(in, inlen, TLV_PUBLICKEY, cpk, 32, &kl) != 0 || kl != 32) return PAIR_E_TLV;
        memcpy(v->peer_eph_pk, cpk, 32);
        rnd(v->hk, v->eph_sk, 32);
        x25519_keypair_from(v->eph_pk, v->eph_sk);
        if (x25519_shared(v->shared, v->eph_sk, cpk) != 0) { *failed = 1; v->state = 0; return err_reply(out, cap, outlen, 2, PAIR_ERR_AUTH); }
        hkdf_sha512(v->shared, 32, S("Pair-Verify-Encrypt-Salt"), S("Pair-Verify-Encrypt-Info"), v->enc_key, 32);
        uint8_t info[32 + PAIR_ID_MAX + 32], sig[64];                /* accessory eph pk | accessory id | controller eph pk */
        memcpy(info, v->eph_pk, 32); memcpy(info + 32, v->id->id, v->id->idlen); memcpy(info + 32 + v->id->idlen, cpk, 32);
        ed25519_sign(sig, info, 32 + v->id->idlen + 32, v->id->ltsk_seed);
        uint8_t sub[256]; tlv_w w; tlv_w_init(&w, sub, sizeof sub);
        tlv_put(&w, TLV_IDENTIFIER, v->id->id, v->id->idlen);
        tlv_put(&w, TLV_SIGNATURE, sig, 64);
        uint8_t enc[256 + 16]; seal_blob(v->enc_key, "PV-Msg02", sub, w.len, enc);
        tlv_w o; tlv_w_init(&o, out, cap);
        tlv_put_u8(&o, TLV_STATE, 2);
        tlv_put(&o, TLV_PUBLICKEY, v->eph_pk, 32);
        tlv_put(&o, TLV_ENCRYPTED, enc, w.len + 16);
        if (o.overflow) return PAIR_E_SPACE;
        *outlen = o.len; v->state = 2; return PAIR_OK;
    }
    if (st == 3) {                                                   /* M3 -> M4 */
        if (v->state != 2) return PAIR_E_STATE;
        uint8_t blob[256], pt[256]; size_t bl;
        if (tlv_get(in, inlen, TLV_ENCRYPTED, blob, sizeof blob, &bl) != 0 || bl < 16 || bl - 16 > sizeof pt) return PAIR_E_TLV;
        v->state = 0;
        if (open_blob(v->enc_key, "PV-Msg03", blob, bl, pt) != 0) { *failed = 1; return err_reply(out, cap, outlen, 4, PAIR_ERR_AUTH); }
        size_t ptl = bl - 16, il, sl;
        uint8_t cid[PAIR_ID_MAX], csig[64], cltpk[32];
        if (tlv_get(pt, ptl, TLV_IDENTIFIER, cid, sizeof cid, &il) != 0 || il == 0 || tlv_get(pt, ptl, TLV_SIGNATURE, csig, 64, &sl) != 0 || sl != 64) {
            *failed = 1; return err_reply(out, cap, outlen, 4, PAIR_ERR_AUTH);
        }
        if (!v->hk || !v->hk->find_peer || v->hk->find_peer(v->hk->ctx, cid, il, cltpk) != 0) { *failed = 1; return err_reply(out, cap, outlen, 4, PAIR_ERR_AUTH); }
        uint8_t info[32 + PAIR_ID_MAX + 32];                         /* controller eph pk | controller id | accessory eph pk */
        memcpy(info, v->peer_eph_pk, 32); memcpy(info + 32, cid, il); memcpy(info + 32 + il, v->eph_pk, 32);
        if (ed25519_verify(csig, info, 32 + il + 32, cltpk) != 0) { *failed = 1; return err_reply(out, cap, outlen, 4, PAIR_ERR_AUTH); }
        memcpy(v->peer_id, cid, il); v->peer_idlen = il;
        tlv_w o; tlv_w_init(&o, out, cap);
        tlv_put_u8(&o, TLV_STATE, 4);
        if (o.overflow) return PAIR_E_SPACE;
        *outlen = o.len; v->state = 4; *done = 1; return PAIR_OK;
    }
    return PAIR_E_STATE;
}

/* ---------------- channel keys ---------------- */
static int derive2(const uint8_t *secret, size_t slen, const void *salt, size_t saltlen, const char *info_read, const char *info_write, pair_channel_keys *k)
{
    if (hkdf_sha512(secret, slen, salt, saltlen, info_read, strlen(info_read), k->read_key, 32)) return PAIR_E_CRYPTO;
    return hkdf_sha512(secret, slen, salt, saltlen, info_write, strlen(info_write), k->write_key, 32) ? PAIR_E_CRYPTO : PAIR_OK;
}
/* Control: the controller's "Write" key decrypts on our side; our write key is the controller's "Read" key (public: pair_ap, helper). */
int pair_derive_control_keys(const uint8_t *secret, size_t slen, pair_channel_keys *k)
{ return derive2(secret, slen, S("Control-Salt"), "Control-Write-Encryption-Key", "Control-Read-Encryption-Key", k); }
/* Events: NOT swapped. LIVI (session_keys.rs events()) and xcertplay (AirPlaySession.kt acceptEvent) both read with the key labelled
   "Events-Read-Encryption-Key" and write with "Events-Write-Encryption-Key", unlike the control channel. */
int pair_derive_events_keys(const uint8_t *secret, size_t slen, pair_channel_keys *k)
{ return derive2(secret, slen, S("Events-Salt"), "Events-Read-Encryption-Key", "Events-Write-Encryption-Key", k); }
/* Data stream: what the phone sends (audio, screen, iAP2 tunnel) is read with the "Output" key, what we send (microphone, tunnel
   replies) is written with the "Input" key: LIVI iap_tunnel.rs listen_duplex, xcertplay CarPlayMediaEngine. The salt is the decimal
   text of streamConnectionID (audio, screen) or of the seed (type 130 tunnel), unsigned 64 bit. */
int pair_derive_datastream_keys(const uint8_t *secret, size_t slen, uint64_t seed, pair_channel_keys *k)
{
    char salt[48]; int n = snprintf(salt, sizeof salt, "DataStream-Salt%llu", (unsigned long long)seed);
    return derive2(secret, slen, salt, (size_t)n, "DataStream-Output-Encryption-Key", "DataStream-Input-Encryption-Key", k);
}
