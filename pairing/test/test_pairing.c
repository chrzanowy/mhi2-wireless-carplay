/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/tlv8.h"
#include "../src/pcrypto.h"
#include "../src/bn.h"
#include "../src/srp.h"
#include "../src/srp_group.h"
#include "../src/pair.h"
#include "../src/frame.h"
#include "../src/authsetup.h"
#include "../src/audio.h"
#include "../src/screen.h"
#include "vectors.h"
#include "vectors2.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static int hexcmp(const uint8_t *p, size_t n, const char *hex)
{ char b[3] = {0}; if (strlen(hex) != 2 * n) return 1; for (size_t i = 0; i < n; i++) { b[0] = hex[2*i]; b[1] = hex[2*i+1]; if (p[i] != (uint8_t)strtoul(b, 0, 16)) return 1; } return 0; }
static size_t unhex(const char *hex, uint8_t *o) { size_t n = strlen(hex) / 2; char b[3] = {0}; for (size_t i = 0; i < n; i++) { b[0] = hex[2*i]; b[1] = hex[2*i+1]; o[i] = (uint8_t)strtoul(b, 0, 16); } return n; }

/* ---------- TLV8 ---------- */
static void test_tlv(void)
{
    uint8_t buf[2048], big[700], got[800]; size_t l; tlv_w w;
    for (int i = 0; i < 700; i++) big[i] = (uint8_t)i;
    tlv_w_init(&w, buf, sizeof buf);
    tlv_put_u8(&w, TLV_STATE, 3); tlv_put(&w, TLV_PUBLICKEY, big, 700); tlv_put(&w, TLV_PROOF, "abc", 3); tlv_put(&w, TLV_SALT, "", 0);
    CHECK(!w.overflow);
    CHECK(tlv_valid(buf, w.len));
    CHECK(tlv_get(buf, w.len, TLV_STATE, got, 1, &l) == 0 && l == 1 && got[0] == 3);
    CHECK(tlv_get(buf, w.len, TLV_PUBLICKEY, got, sizeof got, &l) == 0 && l == 700 && memcmp(got, big, 700) == 0);
    CHECK(tlv_get(buf, w.len, TLV_PROOF, got, 3, &l) == 0 && l == 3);
    CHECK(tlv_get(buf, w.len, TLV_SALT, got, 0, &l) == 0 && l == 0);
    CHECK(tlv_get(buf, w.len, TLV_ERROR, got, 8, &l) == -1);
    CHECK(tlv_get(buf, w.len, TLV_PUBLICKEY, got, 100, &l) == -3);
    CHECK(tlv_get(buf, w.len - 1, TLV_STATE, got, 1, &l) == -2);               /* truncated */
    /* exactly 255 bytes: one item, no empty tail item */
    tlv_w_init(&w, buf, sizeof buf); tlv_put(&w, 5, big, 255); CHECK(w.len == 257);
    tlv_w_init(&w, buf, sizeof buf); tlv_put(&w, 5, big, 510); CHECK(w.len == 514);
    CHECK(tlv_get(buf, w.len, 5, got, sizeof got, &l) == 0 && l == 510);
    tlv_w_init(&w, buf, 10); tlv_put(&w, 5, big, 20); CHECK(w.overflow);
    /* known bytes: State=1, Method=0 */
    tlv_w_init(&w, buf, sizeof buf); tlv_put_u8(&w, TLV_STATE, 1); tlv_put_u8(&w, TLV_METHOD, 0);
    CHECK(w.len == 6 && hexcmp(buf, 6, "060101000100") == 0);
}

/* ---------- primitive known answers ---------- */
static void test_kat(void)
{
    uint8_t a[300], b[300], c[300], d[300], t[16], o[64];
    /* SHA-1 FIPS 180-4 */
    sha1_buf(o, (const uint8_t *)"abc", 3); CHECK(hexcmp(o, 20, "a9993e364706816aba3e25717850c26c9cd0d89d") == 0);
    sha1_buf(o, (const uint8_t *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56);
    CHECK(hexcmp(o, 20, "84983e441c3bd26ebaae4aa1f95129e5e54670f1") == 0);
    /* HKDF-SHA512, independent Python oracle (vectors.h) */
    hkdf_sha512(V_HKDF_IKM, 32, "Control-Salt", 12, "Control-Write-Encryption-Key", 28, o, 64);
    CHECK(memcmp(o, V_HKDF_OUT64, 64) == 0);
    uint8_t ik[64]; for (int i = 0; i < 64; i++) ik[i] = (uint8_t)i;
    hkdf_sha512(ik, 64, "Events-Salt", 11, "Events-Read-Encryption-Key", 26, o, 32);
    CHECK(memcmp(o, V_HKDF_OUT32_EVENTS, 32) == 0);
    /* ChaCha20-Poly1305, RFC 8439 section 2.8.2 */
    uint8_t key[32], nonce[12], aad[12]; unhex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f", key);
    unhex("070000004041424344454647", nonce); unhex("50515253c0c1c2c3c4c5c6c7", aad);
    const char *pt = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    size_t n = strlen(pt);
    aead_seal(key, nonce, aad, 12, (const uint8_t *)pt, n, a, t);
    CHECK(hexcmp(a, 16, "d31a8d34648e60db7b86afbc53ef7ec2") == 0);
    CHECK(hexcmp(t, 16, "1ae10b594f09e26a7e902ecbd0600691") == 0);
    CHECK(aead_open(key, nonce, aad, 12, a, n, t, b) == 0 && memcmp(b, pt, n) == 0);
    t[0] ^= 1; CHECK(aead_open(key, nonce, aad, 12, a, n, t, b) != 0);
    /* X25519, RFC 7748 section 6.1 (Alice and Bob) */
    unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", a);
    unhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", b);
    x25519_keypair_from(c, a); CHECK(hexcmp(c, 32, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a") == 0);
    x25519_keypair_from(d, b); CHECK(hexcmp(d, 32, "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f") == 0);
    uint8_t s1[32], s2[32];
    CHECK(x25519_shared(s1, a, d) == 0 && hexcmp(s1, 32, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742") == 0);
    CHECK(x25519_shared(s2, b, c) == 0 && memcmp(s1, s2, 32) == 0);
    memset(b, 0, 32); CHECK(x25519_shared(c, a, b) != 0);                            /* low-order point refused */
    /* Ed25519, RFC 8032 test 1 (empty message) and test 2 (one byte 0x72) */
    unhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", a);
    ed25519_from_seed(c, a); CHECK(hexcmp(c, 32, "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a") == 0);
    ed25519_sign(d, (const uint8_t *)"", 0, a);
    CHECK(hexcmp(d, 64, "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b") == 0);
    CHECK(ed25519_verify(d, (const uint8_t *)"", 0, c) == 0);
    d[5] ^= 1; CHECK(ed25519_verify(d, (const uint8_t *)"", 0, c) != 0);
    unhex("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb", a);
    ed25519_from_seed(c, a); CHECK(hexcmp(c, 32, "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c") == 0);
    uint8_t m72 = 0x72; ed25519_sign(d, &m72, 1, a);
    CHECK(hexcmp(d, 64, "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00") == 0);
}

static void test_bn_srp(void)
{
    srp_init();
    srp_server s; srp_client c;
    srp_server_start(&s, "Pair-Setup", (const uint8_t *)"3939", 4, V_SALT, V_B_SECRET);
    CHECK(memcmp(s.Bpad, V_B_PUB, 384) == 0);
    srp_client_start(&c, V_A_SECRET);
    CHECK(memcmp(c.Apad, V_A_PUB, 384) == 0);
    srp_client_finish(&c, "Pair-Setup", (const uint8_t *)"3939", 4, V_SALT, s.Bpad);
    CHECK(memcmp(c.K, V_K, 64) == 0 && memcmp(c.M1, V_M1, 64) == 0 && memcmp(c.M2, V_M2, 64) == 0);
    CHECK(srp_server_finish(&s, c.Apad, c.M1) == 0);
    CHECK(memcmp(s.K, V_K, 64) == 0 && memcmp(s.M2, V_M2, 64) == 0);
    /* wrong password */
    srp_client c2; srp_client_start(&c2, V_A_SECRET);
    srp_client_finish(&c2, "Pair-Setup", (const uint8_t *)"0000", 4, V_SALT, s.Bpad);
    srp_server s2; srp_server_start(&s2, "Pair-Setup", (const uint8_t *)"3939", 4, V_SALT, V_B_SECRET);
    CHECK(srp_server_finish(&s2, c2.Apad, c2.M1) == -2);
    /* A = 0 and A = N rejected (A = 2N and larger multiples do not fit in 384 bytes: N has its top bit set) */
    uint8_t zero[384] = {0}; CHECK(srp_server_finish(&s2, zero, V_M1) == -1);
    CHECK((SRP_N3072[0] & 0x80) != 0);
    { srp_server s3; srp_server_start(&s3, "Pair-Setup", (const uint8_t *)"3939", 4, V_SALT, V_B_SECRET);
      CHECK(srp_server_finish(&s3, SRP_N3072, V_M1) == -1); }
    /* A = N - 1 (N is odd) is not a multiple of N: it must pass the range check and fail only at the proof */
    { uint8_t n1[384]; memcpy(n1, SRP_N3072, 384); n1[383] ^= 1;
      srp_server s4; srp_server_start(&s4, "Pair-Setup", (const uint8_t *)"3939", 4, V_SALT, V_B_SECRET);
      CHECK(srp_server_finish(&s4, n1, V_M1) == -2); }
}

/* ---------- self-interop: our own controller drives the server ---------- */
typedef struct { uint8_t id[PAIR_ID_MAX]; size_t idlen; uint8_t pk[32]; int have; } store_t;
static int st_find(void *ctx, const uint8_t *id, size_t n, uint8_t pk[32])
{ store_t *s = ctx; if (!s->have || n != s->idlen || memcmp(id, s->id, n)) return -1; memcpy(pk, s->pk, 32); return 0; }
static int st_save(void *ctx, const uint8_t *id, size_t n, const uint8_t pk[32])
{ store_t *s = ctx; memcpy(s->id, id, n); s->idlen = n; memcpy(s->pk, pk, 32); s->have = 1; return 0; }

typedef struct { uint8_t seed[32], pk[32]; const char *id; } ctl_id;
static const char *CID = "6F0A3C1E-1B6A-4C57-8E55-2F4D0B7C9A11";
#define S(x) (x), (sizeof(x) - 1)

/* method used by ctl_setup's M1, and the decrypted M4 EncryptedData (method 1 only) */
static int g_method = 0;
static uint8_t g_m4_sub[2048]; static size_t g_m4_subl;
/* controller side of pair-setup (M1,M3,M5), returns 0 when everything matched; the accessory's reply M6 is checked too */
static int ctl_setup(pair_setup *srv, const ctl_id *ci, const char *pin, int transient, uint8_t shared_out[64], uint8_t acc_ltpk_out[32], int *srv_failed_at)
{
    uint8_t in[2048], out[2048]; size_t outl; int done, failed; tlv_w w;
    *srv_failed_at = 0;
    tlv_w_init(&w, in, sizeof in); tlv_put_u8(&w, TLV_STATE, 1); tlv_put_u8(&w, TLV_METHOD, (uint8_t)g_method); if (transient) tlv_put_u8(&w, TLV_FLAGS, PAIR_FLAG_TRANSIENT);
    if (pair_setup_step(srv, in, w.len, out, sizeof out, &outl, &done, &failed) != 0 || failed) return -1;
    uint8_t B[384], salt[16]; size_t l;
    if (tlv_get(out, outl, TLV_PUBLICKEY, B, 384, &l) || l != 384 || tlv_get(out, outl, TLV_SALT, salt, 16, &l) || l != 16) return -2;
    srp_client c; uint8_t a[32]; random_fill(a, 32);
    srp_client_start(&c, a); srp_client_finish(&c, "Pair-Setup", (const uint8_t *)pin, strlen(pin), salt, B);
    tlv_w_init(&w, in, sizeof in); tlv_put_u8(&w, TLV_STATE, 3); tlv_put(&w, TLV_PUBLICKEY, c.Apad, 384); tlv_put(&w, TLV_PROOF, c.M1, 64);
    if (pair_setup_step(srv, in, w.len, out, sizeof out, &outl, &done, &failed) != 0) return -3;
    if (failed) { *srv_failed_at = 4; return -4; }
    uint8_t M2[64]; if (tlv_get(out, outl, TLV_PROOF, M2, 64, &l) || l != 64 || memcmp(M2, c.M2, 64)) return -5;
    g_m4_subl = 0;
    {
        static uint8_t m4enc[2100]; size_t el; uint8_t k4[32], n4[12] = {0};
        int has = tlv_get(out, outl, TLV_ENCRYPTED, m4enc, sizeof m4enc, &el) == 0;
        if (has != (g_method == 1)) return -13;                          /* EncryptedData in M4 only for method 1 */
        if (has) {
            if (el < 16 || el - 16 > sizeof g_m4_sub) return -14;
            hkdf_sha512(c.K, 64, S("Pair-Setup-Encrypt-Salt"), S("Pair-Setup-Encrypt-Info"), k4, 32);
            memcpy(n4 + 4, "PS-Msg04", 8);
            if (aead_open(k4, n4, NULL, 0, m4enc, el - 16, m4enc + el - 16, g_m4_sub)) return -15;
            g_m4_subl = el - 16;
        }
    }
    memcpy(shared_out, c.K, 64);
    if (transient) return done ? 0 : -6;
    if (done) return -7;
    /* M5 */
    uint8_t key[32], x[32], info[32 + PAIR_ID_MAX + 32], sig[64], sub[512], enc[512 + 16];
    hkdf_sha512(c.K, 64, S("Pair-Setup-Controller-Sign-Salt"), S("Pair-Setup-Controller-Sign-Info"), x, 32);
    size_t il = strlen(ci->id); memcpy(info, x, 32); memcpy(info + 32, ci->id, il); memcpy(info + 32 + il, ci->pk, 32);
    ed25519_sign(sig, info, 32 + il + 32, ci->seed);
    tlv_w sw; tlv_w_init(&sw, sub, sizeof sub); tlv_put(&sw, TLV_IDENTIFIER, ci->id, il); tlv_put(&sw, TLV_PUBLICKEY, ci->pk, 32); tlv_put(&sw, TLV_SIGNATURE, sig, 64);
    hkdf_sha512(c.K, 64, S("Pair-Setup-Encrypt-Salt"), S("Pair-Setup-Encrypt-Info"), key, 32);
    uint8_t nc[12] = {0}; memcpy(nc + 4, "PS-Msg05", 8); aead_seal(key, nc, NULL, 0, sub, sw.len, enc, enc + sw.len);
    tlv_w_init(&w, in, sizeof in); tlv_put_u8(&w, TLV_STATE, 5); tlv_put(&w, TLV_ENCRYPTED, enc, sw.len + 16);
    if (pair_setup_step(srv, in, w.len, out, sizeof out, &outl, &done, &failed) != 0 || failed || !done) { *srv_failed_at = 6; return -8; }
    uint8_t blob[600], pt[600]; size_t bl;
    if (tlv_get(out, outl, TLV_ENCRYPTED, blob, sizeof blob, &bl) || bl < 16) return -9;
    memcpy(nc + 4, "PS-Msg06", 8);
    if (aead_open(key, nc, NULL, 0, blob, bl - 16, blob + bl - 16, pt)) return -10;
    uint8_t aid[PAIR_ID_MAX], apk[32], asig[64]; size_t ail, k1, k2;
    if (tlv_get(pt, bl - 16, TLV_IDENTIFIER, aid, sizeof aid, &ail) || tlv_get(pt, bl - 16, TLV_PUBLICKEY, apk, 32, &k1) || tlv_get(pt, bl - 16, TLV_SIGNATURE, asig, 64, &k2)) return -11;
    hkdf_sha512(c.K, 64, S("Pair-Setup-Accessory-Sign-Salt"), S("Pair-Setup-Accessory-Sign-Info"), x, 32);
    memcpy(info, x, 32); memcpy(info + 32, aid, ail); memcpy(info + 32 + ail, apk, 32);
    if (ed25519_verify(asig, info, 32 + ail + 32, apk)) return -12;
    memcpy(acc_ltpk_out, apk, 32);
    return 0;
}
/* controller side of pair-verify; fills the controller-side control keys; stops early when `tamper` (flip a bit in M3) */
static int ctl_verify(pair_verify *srv, const ctl_id *ci, const uint8_t *expect_acc_pk, pair_channel_keys *ck, int tamper, int *srv_failed)
{
    uint8_t in[1024], out[1024]; size_t outl; int done, failed; tlv_w w; size_t l;
    uint8_t esk[32], epk[32]; random_fill(esk, 32); x25519_keypair_from(epk, esk);
    tlv_w_init(&w, in, sizeof in); tlv_put_u8(&w, TLV_STATE, 1); tlv_put(&w, TLV_PUBLICKEY, epk, 32);
    if (pair_verify_step(srv, in, w.len, out, sizeof out, &outl, &done, &failed) != 0 || failed) return -1;
    uint8_t apk_e[32], blob[300], pt[300], shared[32], key[32];
    if (tlv_get(out, outl, TLV_PUBLICKEY, apk_e, 32, &l) || l != 32 || tlv_get(out, outl, TLV_ENCRYPTED, blob, sizeof blob, &l) || l < 16) return -2;
    size_t bl = l;
    x25519_shared(shared, esk, apk_e);
    hkdf_sha512(shared, 32, S("Pair-Verify-Encrypt-Salt"), S("Pair-Verify-Encrypt-Info"), key, 32);
    uint8_t nc[12] = {0}; memcpy(nc + 4, "PV-Msg02", 8);
    if (aead_open(key, nc, NULL, 0, blob, bl - 16, blob + bl - 16, pt)) return -3;
    uint8_t aid[PAIR_ID_MAX], asig[64]; size_t ail, sl;
    if (tlv_get(pt, bl - 16, TLV_IDENTIFIER, aid, sizeof aid, &ail) || tlv_get(pt, bl - 16, TLV_SIGNATURE, asig, 64, &sl)) return -4;
    uint8_t info[32 + PAIR_ID_MAX + 32]; memcpy(info, apk_e, 32); memcpy(info + 32, aid, ail); memcpy(info + 32 + ail, epk, 32);
    if (ed25519_verify(asig, info, 32 + ail + 32, expect_acc_pk)) return -5;
    size_t il = strlen(ci->id); uint8_t sig[64], sub[200], enc[216];
    memcpy(info, epk, 32); memcpy(info + 32, ci->id, il); memcpy(info + 32 + il, apk_e, 32);
    ed25519_sign(sig, info, 32 + il + 32, ci->seed);
    tlv_w sw; tlv_w_init(&sw, sub, sizeof sub); tlv_put(&sw, TLV_IDENTIFIER, ci->id, il); tlv_put(&sw, TLV_SIGNATURE, sig, 64);
    memcpy(nc + 4, "PV-Msg03", 8); aead_seal(key, nc, NULL, 0, sub, sw.len, enc, enc + sw.len);
    if (tamper) enc[3] ^= 0x80;
    tlv_w_init(&w, in, sizeof in); tlv_put_u8(&w, TLV_STATE, 3); tlv_put(&w, TLV_ENCRYPTED, enc, sw.len + 16);
    if (pair_verify_step(srv, in, w.len, out, sizeof out, &outl, &done, &failed) != 0) return -6;
    *srv_failed = failed;
    if (failed) return -7;
    if (!done) return -8;
    pair_channel_keys sk;                                         /* controller view: its write key = server read key */
    pair_derive_control_keys(shared, 32, &sk);
    memcpy(ck, &sk, sizeof sk);
    return 0;
}
static uint8_t rng_ctr = 1;
static void test_fixed_rng(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = rng_ctr++; }

static void test_selfinterop(void)
{
    ctl_id ci; memset(&ci, 0, sizeof ci); for (int i = 0; i < 32; i++) ci.seed[i] = (uint8_t)(0x30 + i);
    ed25519_from_seed(ci.pk, ci.seed); ci.id = CID;
    uint8_t aseed[32]; for (int i = 0; i < 32; i++) aseed[i] = (uint8_t)(0xA0 + i);
    pair_identity acc; pair_identity_set(&acc, "A3F1C2D4-0000-4000-8000-00000000BEEF", aseed);
    store_t store; memset(&store, 0, sizeof store);
    pair_hooks hk = { .ctx = &store, .find_peer = st_find, .save_peer = st_save };

    /* normal pair-setup M1..M6, then verify M1..M4, then encrypted frames */
    pair_setup su; pair_setup_init(&su, &acc, &hk, "3939");
    uint8_t shared[64], apk[32]; int fa;
    CHECK(ctl_setup(&su, &ci, "3939", 0, shared, apk, &fa) == 0);
    CHECK(store.have && store.idlen == strlen(CID) && memcmp(store.pk, ci.pk, 32) == 0);
    CHECK(memcmp(apk, acc.ltpk, 32) == 0);
    CHECK(su.state == 6);

    pair_verify pv; pair_verify_init(&pv, &acc, &hk);
    pair_channel_keys ck; int vf = 0;
    CHECK(ctl_verify(&pv, &ci, acc.ltpk, &ck, 0, &vf) == 0);
    pair_channel_keys sk; CHECK(pair_derive_control_keys(pv.shared, 32, &sk) == 0);
    CHECK(memcmp(sk.read_key, ck.read_key, 32) == 0 && memcmp(sk.read_key, sk.write_key, 32) != 0);
    /* controller sends with "Control-Write" = server read_key; server answers with write_key */
    frame_dir c_tx, c_rx, s_rx, s_tx;
    frame_dir_init(&c_tx, ck.read_key); frame_dir_init(&s_rx, sk.read_key); frame_dir_set_max(&c_tx, FRAME_HAP_MAX_PLAIN);
    frame_dir_init(&s_tx, sk.write_key); frame_dir_init(&c_rx, ck.write_key);
    uint8_t msg[3000], wire[3300], back[3000]; for (size_t i = 0; i < sizeof msg; i++) msg[i] = (uint8_t)(i * 7);
    long wl = frame_seal_stream(&c_tx, msg, sizeof msg, wire, sizeof wire);
    CHECK(wl == (long)(sizeof msg + 3 * FRAME_OVERHEAD));
    size_t pos = 0, got = 0, used, ol;
    while (pos < (size_t)wl) { int r = frame_open(&s_rx, wire + pos, (size_t)wl - pos, back + got, sizeof back - got, &used, &ol); if (r) break; pos += used; got += ol; }
    CHECK(got == sizeof msg && memcmp(back, msg, got) == 0);
    long wl2 = frame_seal_stream(&s_tx, (const uint8_t *)"RTSP/1.0 200 OK\r\n", 17, wire, sizeof wire);
    CHECK(frame_open(&c_rx, wire, (size_t)wl2, back, sizeof back, &used, &ol) == FRAME_OK && ol == 17 && memcmp(back, "RTSP/1.0 200 OK\r\n", 17) == 0);
    /* partial frame, tamper, replay, over-long length */
    int n1 = frame_seal(&c_tx, (const uint8_t *)"hello", 5, wire, sizeof wire);
    CHECK(frame_open(&s_rx, wire, 4, back, sizeof back, &used, &ol) == FRAME_NEED_MORE);
    CHECK(frame_open(&s_rx, wire, 1, back, sizeof back, &used, &ol) == FRAME_NEED_MORE);
    wire[4] ^= 1; CHECK(frame_open(&s_rx, wire, (size_t)n1, back, sizeof back, &used, &ol) == FRAME_BAD_TAG); wire[4] ^= 1;
    wire[0] ^= 1; CHECK(frame_open(&s_rx, wire, (size_t)n1, back, sizeof back, &used, &ol) == FRAME_BAD_TAG); wire[0] ^= 1;   /* length is authenticated */
    CHECK(frame_open(&s_rx, wire, (size_t)n1, back, sizeof back, &used, &ol) == FRAME_OK);          /* counter was not advanced by the failures */
    CHECK(frame_open(&s_rx, wire, (size_t)n1, back, sizeof back, &used, &ol) == FRAME_BAD_TAG);     /* replay of the same frame */
    uint8_t big[4] = {0x01, 0x40, 0, 0}; CHECK(frame_open(&s_rx, big, 4, back, sizeof back, &used, &ol) == FRAME_BAD_LEN);   /* 0x4001 */
    CHECK(frame_seal(&c_tx, msg, 0x4001, wire, sizeof wire) == FRAME_BAD_LEN);

    /* verify with tampered M3, with an unknown controller, after a wrong-PIN setup */
    pair_verify pv2; pair_verify_init(&pv2, &acc, &hk); vf = 0;
    CHECK(ctl_verify(&pv2, &ci, acc.ltpk, &ck, 1, &vf) == -7 && vf == 1);
    store_t empty; memset(&empty, 0, sizeof empty); pair_hooks hk2 = hk; hk2.ctx = &empty;
    pair_verify pv3; pair_verify_init(&pv3, &acc, &hk2); vf = 0;
    CHECK(ctl_verify(&pv3, &ci, acc.ltpk, &ck, 0, &vf) == -7 && vf == 1);
    pair_setup bad; pair_setup_init(&bad, &acc, &hk2, "3939");
    CHECK(ctl_setup(&bad, &ci, "1234", 0, shared, apk, &fa) == -4 && fa == 4);
    CHECK(empty.have == 0);                                                           /* nothing stored after a wrong PIN */
    /* a flipped bit in M5 must be refused and store nothing */
    /* transient flavour: M1..M4 only, shared key usable for the control channel */
    pair_setup tr; pair_setup_init(&tr, &acc, &hk2, "3939");
    CHECK(ctl_setup(&tr, &ci, "3939", 1, shared, apk, &fa) == 0 && empty.have == 0);
    CHECK(memcmp(tr.shared, shared, 64) == 0);
    /* method 1 (MFi) refused without a coprocessor hook */
    pair_setup m1; pair_setup_init(&m1, &acc, &hk2, "3939");
    uint8_t in[16], out[600]; size_t ol2; int dn, fl; tlv_w w; tlv_w_init(&w, in, sizeof in); tlv_put_u8(&w, TLV_STATE, 1); tlv_put_u8(&w, TLV_METHOD, 1);
    CHECK(pair_setup_step(&m1, in, w.len, out, sizeof out, &ol2, &dn, &fl) == 0 && fl == 1 && hexcmp(out, ol2, "060102" "0701" "06") == 0);
    /* out-of-order step */
    tlv_w_init(&w, in, sizeof in); tlv_put_u8(&w, TLV_STATE, 5);
    CHECK(pair_setup_step(&m1, in, w.len, out, sizeof out, &ol2, &dn, &fl) == PAIR_E_STATE);
    /* injected randomness gives a reproducible M2 (same salt and B) */
    pair_hooks hk3 = hk; hk3.rng = test_fixed_rng;
    pair_setup d1, d2; pair_setup_init(&d1, &acc, &hk3, "3939"); pair_setup_init(&d2, &acc, &hk3, "3939");
    uint8_t m1msg[6] = {6, 1, 1, 0, 1, 0}, o1[600], o2[600]; size_t l1, l2;
    rng_ctr = 1; pair_setup_step(&d1, m1msg, 6, o1, sizeof o1, &l1, &dn, &fl);
    rng_ctr = 1; pair_setup_step(&d2, m1msg, 6, o2, sizeof o2, &l2, &dn, &fl);
    CHECK(l1 == l2 && l1 > 400 && memcmp(o1, o2, l1) == 0);
}


/* ---------- cross-check against the two open receiver stacks (independent Python oracle, vectors2.h) ---------- */
typedef struct { int major; uint8_t digest[32]; size_t dlen; } fake_chip;
static int fc_cert(void *c, uint8_t *o, size_t cap, size_t *l) { (void)c; if (cap < sizeof W_AS_CERT) return -1; memcpy(o, W_AS_CERT, sizeof W_AS_CERT); *l = sizeof W_AS_CERT; return 0; }
static int fc_sign(void *c, const uint8_t *d, size_t dl, uint8_t *o, size_t cap, size_t *l)
{ fake_chip *f = c; if (dl > 32 || cap < sizeof W_AS_SIG) return -1; memcpy(f->digest, d, dl); f->dlen = dl; memcpy(o, W_AS_SIG, sizeof W_AS_SIG); *l = sizeof W_AS_SIG; return 0; }
static int fc_major(void *c) { return ((fake_chip *)c)->major; }
static void test_refs(void)
{
    /* SRP proofs: A and B padded to 384 bytes (both references); the vector has a zero leading byte in both */
    srp_init();
    srp_server s; srp_client c;
    srp_server_start(&s, "Pair-Setup", (const uint8_t *)"3939", 4, W_SALT, W_B_SECRET);
    CHECK(memcmp(s.Bpad, W_B_PUB, 384) == 0 && s.Bpad[0] == 0);
    srp_client_start(&c, W_A_SECRET);
    CHECK(memcmp(c.Apad, W_A_PUB, 384) == 0 && c.Apad[0] == 0);
    srp_client_finish(&c, "Pair-Setup", (const uint8_t *)"3939", 4, W_SALT, s.Bpad);
    CHECK(memcmp(c.K, W_K, 64) == 0 && memcmp(c.M1, W_M1, 64) == 0 && memcmp(c.M2, W_M2, 64) == 0 && memcmp(c.M1, W_M1_MINIMAL, 64) != 0);
    CHECK(srp_server_finish(&s, W_A_PUB, W_M1) == 0 && memcmp(s.M2, W_M2, 64) == 0);
    srp_server s2; srp_server_start(&s2, "Pair-Setup", (const uint8_t *)"3939", 4, W_SALT, W_B_SECRET);
    CHECK(srp_server_finish(&s2, W_A_PUB, W_M1_MINIMAL) == -2);          /* the old minimal-length proof is refused */
    /* channel keys: control swapped, events NOT swapped, data stream Output = read, Input = write */
    pair_channel_keys k;
    CHECK(pair_derive_control_keys(W_SHARED, 32, &k) == 0 && !memcmp(k.read_key, W_CONTROL_READ, 32) && !memcmp(k.write_key, W_CONTROL_WRITE, 32));
    CHECK(pair_derive_events_keys(W_SHARED, 32, &k) == 0 && !memcmp(k.read_key, W_EVENTS_READ, 32) && !memcmp(k.write_key, W_EVENTS_WRITE, 32));
    CHECK(pair_derive_datastream_keys(W_SHARED, 32, W_STREAM_ID, &k) == 0 && !memcmp(k.read_key, W_DS_OUT, 32) && !memcmp(k.write_key, W_DS_IN, 32));
    /* AES-128-CTR known answers (FIPS 197 block, SP 800-38A F.5.1 four blocks) */
    {
        uint8_t key[16], iv[16], pt[64], o[64], blk[16];
        unhex("00112233445566778899aabbccddeeff", blk);
        unhex("2b7e151628aed2a6abf7158809cf4f3c", key); unhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff", iv);
        unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710", pt);
        aes128_ctr(key, iv, pt, 64, o);
        CHECK(hexcmp(o, 64, "874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff5ae4df3edbd5d35e5b4f09020db03eab1e031dda2fbe03d1792170a0f3009cee") == 0);
        aes128_ctr(key, iv, pt, 21, o);      /* partial last block */
        CHECK(hexcmp(o, 21, "874d6191b620e3261bef6864990db6ce9806f66b79") == 0);
        unhex("000102030405060708090a0b0c0d0e0f", key);   /* FIPS 197 C.1: E(key, block) equals CTR keystream for iv = block, input zero */
        aes128_ctr(key, blk, (const uint8_t[16]){0}, 16, o);
        CHECK(hexcmp(o, 16, "69c4e0d86a7b0430d8cdb78070b4c55a") == 0);
    }
    /* /auth-setup: both digest variants, response layout */
    {
        fake_chip fc; auth_setup_signer sg = {&fc, fc_cert, fc_sign, fc_major};
        uint8_t out[512]; size_t ol;
        fc.major = 2;
        CHECK(auth_setup_respond(&sg, W_AS_EPH_SK, W_AS_REQ, sizeof W_AS_REQ, out, sizeof out, &ol) == AUTHSETUP_OK);
        CHECK(ol == sizeof W_AS_RESP && !memcmp(out, W_AS_RESP, ol) && fc.dlen == 20 && !memcmp(fc.digest, W_AS_DIGEST_SHA1, 20));
        fc.major = 3;
        CHECK(auth_setup_respond(&sg, W_AS_EPH_SK, W_AS_REQ, sizeof W_AS_REQ, out, sizeof out, &ol) == AUTHSETUP_OK);
        CHECK(ol == sizeof W_AS_RESP && !memcmp(out, W_AS_RESP, ol) && fc.dlen == 32 && !memcmp(fc.digest, W_AS_DIGEST_SHA256, 32));
        CHECK(auth_setup_respond(&sg, W_AS_EPH_SK, W_AS_REQ, 32, out, sizeof out, &ol) == AUTHSETUP_E_REQUEST);       /* length */
        { uint8_t bad[33]; memcpy(bad, W_AS_REQ, 33); bad[0] = 2; CHECK(auth_setup_respond(&sg, W_AS_EPH_SK, bad, 33, out, sizeof out, &ol) == AUTHSETUP_E_REQUEST); }
        { uint8_t low[33] = {1}; CHECK(auth_setup_respond(&sg, W_AS_EPH_SK, low, 33, out, sizeof out, &ol) == AUTHSETUP_E_KEY); }   /* low-order point */
        CHECK(auth_setup_respond(&sg, W_AS_EPH_SK, W_AS_REQ, sizeof W_AS_REQ, out, 60, &ol) == AUTHSETUP_E_SPACE);
    }
    /* audio packets: open the oracle's packet, re-seal to the same bytes, tamper, short, wrong counter */
    {
        uint8_t o[128], p2[128]; size_t ol;
        CHECK(audio_pkt_open(W_DS_OUT, W_AU_PKT, sizeof W_AU_PKT, o, sizeof o, &ol) == AUDIO_OK && ol == AUDIO_RTP_HDR + sizeof W_AU_PAYLOAD);
        CHECK(!memcmp(o, W_AU_HDR, 12) && !memcmp(o + 12, W_AU_PAYLOAD, sizeof W_AU_PAYLOAD));
        CHECK(audio_pkt_seal(W_DS_OUT, W_AU_HDR, W_AU_PAYLOAD, sizeof W_AU_PAYLOAD, W_AU_CTR, p2, sizeof p2) == (int)sizeof W_AU_PKT && !memcmp(p2, W_AU_PKT, sizeof W_AU_PKT));
        memcpy(p2, W_AU_PKT, sizeof W_AU_PKT); p2[5] ^= 1;                                                   /* AAD covers timestamp and SSRC */
        CHECK(audio_pkt_open(W_DS_OUT, p2, sizeof W_AU_PKT, o, sizeof o, &ol) == AUDIO_E_TAG);
        memcpy(p2, W_AU_PKT, sizeof W_AU_PKT); p2[0] ^= 1; p2[2] ^= 1;                                       /* the first four header bytes are not authenticated */
        CHECK(audio_pkt_open(W_DS_OUT, p2, sizeof W_AU_PKT, o, sizeof o, &ol) == AUDIO_OK);
        memcpy(p2, W_AU_PKT, sizeof W_AU_PKT); p2[sizeof W_AU_PKT - 8] ^= 1;
        CHECK(audio_pkt_open(W_DS_OUT, p2, sizeof W_AU_PKT, o, sizeof o, &ol) == AUDIO_E_TAG);
        CHECK(audio_pkt_open(W_DS_OUT, W_AU_PKT, 35, o, sizeof o, &ol) == AUDIO_E_SHORT);
        CHECK(audio_pkt_open(W_DS_IN, W_AU_PKT, sizeof W_AU_PKT, o, sizeof o, &ol) == AUDIO_E_TAG);          /* the other direction's key */
        CHECK(audio_pkt_open(W_DS_OUT, W_AU_PKT, sizeof W_AU_PKT, o, 20, &ol) == AUDIO_E_SPACE);
        /* an empty payload still has header, tag and counter */
        CHECK(audio_pkt_seal(W_DS_IN, W_AU_HDR, W_AU_PAYLOAD, 0, 1, p2, sizeof p2) == AUDIO_RTP_HDR + AUDIO_TAIL);
        CHECK(audio_pkt_open(W_DS_IN, p2, AUDIO_RTP_HDR + AUDIO_TAIL, o, sizeof o, &ol) == AUDIO_OK && ol == AUDIO_RTP_HDR);
        { uint64_t c; CHECK(audio_pkt_counter(W_AU_PKT, sizeof W_AU_PKT, &c) == AUDIO_OK && c == W_AU_CTR && audio_pkt_counter(W_AU_PKT, 35, &c) == AUDIO_E_SHORT); }
    }
    /* anti-replay window on the nonce counter */
    {
        struct audio_replay w; memset(&w, 0, sizeof w);
        CHECK(audio_replay_check(&w, 0) == AUDIO_OK); audio_replay_mark(&w, 0);
        CHECK(audio_replay_check(&w, 0) == AUDIO_E_REPLAY);
        for (uint64_t c = 1; c <= 100; c++) { if (c == 50) continue; CHECK(audio_replay_check(&w, c) == AUDIO_OK); audio_replay_mark(&w, c); }
        CHECK(audio_replay_check(&w, 99) == AUDIO_E_REPLAY && audio_replay_check(&w, 50) == AUDIO_OK);      /* reordered within the window */
        audio_replay_mark(&w, 50); CHECK(audio_replay_check(&w, 50) == AUDIO_E_REPLAY);
        audio_replay_mark(&w, 100 + AUDIO_REPLAY_WINDOW - 1);                                              /* slide: 100 stays inside, 99 drops out */
        CHECK(audio_replay_check(&w, 100) == AUDIO_E_REPLAY && audio_replay_check(&w, 99) == AUDIO_E_OLD && audio_replay_check(&w, 101) == AUDIO_OK);
        audio_replay_mark(&w, 5000);                                                                       /* jump beyond the window: cleared */
        CHECK(audio_replay_check(&w, 4999) == AUDIO_OK && audio_replay_check(&w, 5000) == AUDIO_E_REPLAY && audio_replay_check(&w, 5000 - AUDIO_REPLAY_WINDOW) == AUDIO_E_OLD);
        audio_replay_mark(&w, UINT64_MAX); CHECK(audio_replay_check(&w, UINT64_MAX) == AUDIO_E_REPLAY && audio_replay_check(&w, UINT64_MAX - 1) == AUDIO_OK);
        /* counter 2^64-1 reached by a small step must not wrap the sliding loop (review B-R1) */
        { struct audio_replay m; memset(&m, 0, sizeof m);
          audio_replay_mark(&m, UINT64_MAX - 5); audio_replay_mark(&m, UINT64_MAX);
          CHECK(m.top == UINT64_MAX && audio_replay_check(&m, UINT64_MAX) == AUDIO_E_REPLAY && audio_replay_check(&m, UINT64_MAX - 5) == AUDIO_E_REPLAY
                && audio_replay_check(&m, UINT64_MAX - 3) == AUDIO_OK);
          audio_replay_mark(&m, UINT64_MAX - 3); CHECK(audio_replay_check(&m, UINT64_MAX - 3) == AUDIO_E_REPLAY);
          struct audio_replay m2; memset(&m2, 0, sizeof m2);
          audio_replay_mark(&m2, UINT64_MAX - 1); audio_replay_mark(&m2, UINT64_MAX); CHECK(m2.top == UINT64_MAX); }
    }
    /* frames up to 0x4000 bytes in one frame, HAP limit on request */
    {
        static uint8_t big[0x4000 + 18], rb[0x4000]; frame_dir tx, rx; uint8_t key[32] = {7}, in[0x4000]; size_t used, ol;
        for (size_t i = 0; i < sizeof in; i++) in[i] = (uint8_t)i;
        frame_dir_init(&tx, key); frame_dir_init(&rx, key);
        CHECK(frame_seal(&tx, in, 0x4000, big, sizeof big) == 0x4000 + 18 && big[0] == 0 && big[1] == 0x40);
        CHECK(frame_open(&rx, big, sizeof big, rb, sizeof rb, &used, &ol) == FRAME_OK && ol == 0x4000 && !memcmp(rb, in, 0x4000));
        frame_dir_set_max(&tx, FRAME_HAP_MAX_PLAIN);
        CHECK(frame_seal(&tx, in, 1025, big, sizeof big) == FRAME_BAD_LEN);
    }
}

/* ---------- method 1 (MFi) end to end, screen records, microphone, stream ids ---------- */
typedef struct { uint8_t dg[32]; size_t dl; } chip2;
static const uint8_t CERT2[908] = {0x30, 0x82, 0x03, 0x88};
static int c2_cert(void *c, uint8_t *o, size_t cap, size_t *l) { (void)c; if (cap < sizeof CERT2) return -1; memcpy(o, CERT2, sizeof CERT2); *l = sizeof CERT2; return 0; }
static chip2 g_chip;                                   /* the chip ignores ctx (ctx is the peer store) */
static int c2_sign(void *c, const uint8_t *d, size_t dl, uint8_t *o, size_t cap, size_t *l)
{ chip2 *f = &g_chip; (void)c; if (cap < 128) return -1; memcpy(f->dg, d, dl); f->dl = dl; for (int i = 0; i < 128; i++) o[i] = (uint8_t)(0x55 ^ i); *l = 128; return 0; }
typedef struct { uint8_t pk[8][1500]; size_t n[8]; int cnt, fail_at; } sink;
static int sink_emit(void *ctx, const uint8_t *p, size_t n) { sink *s = ctx; if (s->cnt == s->fail_at) return -77; memcpy(s->pk[s->cnt], p, n); s->n[s->cnt++] = n; return 0; }
static void test_stage5(void)
{
    ctl_id ci; memset(&ci, 0, sizeof ci); for (int i = 0; i < 32; i++) ci.seed[i] = (uint8_t)(0x50 + i);
    ed25519_from_seed(ci.pk, ci.seed); ci.id = CID;
    uint8_t aseed[32]; for (int i = 0; i < 32; i++) aseed[i] = (uint8_t)(0xC0 + i);
    pair_identity acc; pair_identity_set(&acc, "A3F1C2D4-0000-4000-8000-00000000BEEF", aseed);
    store_t store; memset(&store, 0, sizeof store); memset(&g_chip, 0, sizeof g_chip);
    pair_hooks hk = { .ctx = &store, .find_peer = st_find, .save_peer = st_save };
    pair_hooks hc = { .ctx = NULL, .find_peer = NULL, .save_peer = NULL, .mfi_cert = c2_cert, .mfi_sign = c2_sign };
    /* method 1 with a chip: M4 carries EncryptedData(cert 9, signature 10) under PS-Msg04; M6 has no MFi items */
    pair_setup su; pair_setup_init(&su, &acc, &hc, "3939");
    uint8_t shared[64], apk[32]; int fa;
    g_method = 1;
    CHECK(ctl_setup(&su, &ci, "3939", 1, shared, apk, &fa) == 0);       /* transient: stops after M4, store hooks not needed */
    g_method = 0;
    {
        uint8_t v[1100]; size_t l, sl; uint8_t mk[32], dg[20];
        CHECK(g_m4_subl > 0 && tlv_get(g_m4_sub, g_m4_subl, TLV_CERTIFICATE, v, sizeof v, &l) == 0 && l == sizeof CERT2 && !memcmp(v, CERT2, l));
        CHECK(tlv_get(g_m4_sub, g_m4_subl, TLV_SIGNATURE, v, sizeof v, &sl) == 0 && sl == 128 && v[0] == 0x55 && v[127] == (0x55 ^ 127));
        hkdf_sha512(shared, 64, S("MFi-Pair-Setup-Salt"), S("MFi-Pair-Setup-Info"), mk, 32); sha1_buf(dg, mk, 32);
        CHECK(g_chip.dl == 20 && !memcmp(g_chip.dg, dg, 20));                   /* the chip signed SHA-1 of the HKDF challenge */
    }
    /* full method-1 setup M1..M6 (store + chip through one ctx holding both) */
    {
        pair_setup s2; pair_hooks h2 = hk; h2.mfi_cert = c2_cert; h2.mfi_sign = c2_sign;
        store_t st2; memset(&st2, 0, sizeof st2); h2.ctx = &st2;
        pair_setup_init(&s2, &acc, &h2, "3939");
        g_method = 1;
        int r = ctl_setup(&s2, &ci, "3939", 0, shared, apk, &fa);
        g_method = 0;
        CHECK(r == 0 && st2.have && !memcmp(st2.pk, ci.pk, 32) && !memcmp(apk, acc.ltpk, 32) && g_m4_subl > 900);
    }
    /* method 0 has no EncryptedData in M4 (ctl_setup returns -13 otherwise) */
    { pair_setup s3; store_t st3; memset(&st3, 0, sizeof st3); pair_hooks h3 = hk; h3.ctx = &st3; pair_setup_init(&s3, &acc, &h3, "3939");
      CHECK(ctl_setup(&s3, &ci, "3939", 0, shared, apk, &fa) == 0 && g_m4_subl == 0); }

    /* screen records */
    {
        uint8_t key[32]; for (int i = 0; i < 32; i++) key[i] = (uint8_t)(3 * i + 1);
        screen_dir tx, rx; screen_dir_init(&tx, key); screen_dir_init(&rx, key);
        uint8_t hdr[SCREEN_HDR]; memset(hdr, 0, sizeof hdr); hdr[8] = 0x11; hdr[100] = 0x22;      /* opcode 0, a timestamp, filler */
        static uint8_t body[5000], rec[5200], back[5200]; for (size_t i = 0; i < sizeof body; i++) body[i] = (uint8_t)(i * 13);
        int n = screen_record_seal(&tx, hdr, body, sizeof body, rec, sizeof rec);
        size_t tot = 0, bl = 0; unsigned op = 9;
        CHECK(n == SCREEN_HDR + 5000 + 16 && rec[0] == (uint8_t)(5016 & 0xff) && rec[1] == (uint8_t)(5016 >> 8));
        CHECK(screen_record_len(rec, 127, &tot) == SCREEN_NEED_MORE);
        CHECK(screen_record_len(rec, (size_t)n, &tot) == SCREEN_OK && tot == (size_t)n);
        rec[100] ^= 1;                                                            /* AAD = the whole header */
        CHECK(screen_record_open(&rx, rec, (size_t)n, back, sizeof back, &bl, &op) == SCREEN_E_TAG && rx.counter == 0);
        rec[100] ^= 1;
        CHECK(screen_record_open(&rx, rec, (size_t)n, back, sizeof back, &bl, &op) == SCREEN_OK && op == 0 && bl == 5000 && !memcmp(back, body, 5000) && rx.counter == 1);
        CHECK(screen_record_open(&rx, rec, (size_t)n, back, sizeof back, &bl, &op) == SCREEN_E_TAG);   /* replay: counter moved on */
        int n2 = screen_record_seal(&tx, hdr, body, 10, rec, sizeof rec);         /* second frame uses counter 1 */
        CHECK(screen_record_open(&rx, rec, (size_t)n2, back, sizeof back, &bl, &op) == SCREEN_OK && bl == 10 && rx.counter == 2);
        hdr[4] = SCREEN_OP_CONFIG;                                                /* VideoConfig: clear, no counter use */
        int n3 = screen_record_seal(&tx, hdr, body, 40, rec, sizeof rec);
        CHECK(n3 == SCREEN_HDR + 40 && !memcmp(rec + SCREEN_HDR, body, 40));
        CHECK(screen_record_open(&rx, rec, (size_t)n3, back, sizeof back, &bl, &op) == SCREEN_OK && op == SCREEN_OP_CONFIG && bl == 40 && rx.counter == 2);
        uint8_t h0[SCREEN_HDR + 5] = {0}; h0[0] = 5;                              /* frame shorter than a tag: refused, never clear */
        memset(back, 0xee, 5);
        CHECK(screen_record_open(&rx, h0, sizeof h0, back, sizeof back, &bl, &op) == SCREEN_E_LEN && rx.counter == 2 && back[0] == 0xee);
        uint8_t h15[SCREEN_HDR + 15] = {0}; h15[0] = 15;                          /* 15 bytes: one short of a tag */
        CHECK(screen_record_open(&rx, h15, sizeof h15, back, sizeof back, &bl, &op) == SCREEN_E_LEN && rx.counter == 2);
        {   /* unknown opcodes (3, 7, 255) with a body >= 16 bytes: refused, counter untouched, nothing copied */
            static const unsigned ops[] = { 3, 7, 255 };
            for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
                uint8_t hu[SCREEN_HDR + 40] = {0}; hu[0] = 40; hu[4] = (uint8_t)ops[i];
                memset(back, 0xee, 40); op = 9;
                CHECK(screen_record_open(&rx, hu, sizeof hu, back, sizeof back, &bl, &op) == SCREEN_E_OPCODE && op == ops[i] && rx.counter == 2 && back[0] == 0xee);
            }
            hdr[4] = SCREEN_OP_FRAME;                                             /* the next frame still opens with counter 2 */
            int n4 = screen_record_seal(&tx, hdr, body, 24, rec, sizeof rec);
            CHECK(n4 > 0 && screen_record_open(&rx, rec, (size_t)n4, back, sizeof back, &bl, &op) == SCREEN_OK && op == 0 && bl == 24 && rx.counter == 3);
        }
        h0[0] = 1; h0[3] = 2;                                                     /* body above 16 MiB */
        CHECK(screen_record_len(h0, sizeof h0, &tot) == SCREEN_E_LEN);
    }
    /* microphone: 3000 bytes of 16-bit stereo (4-byte frames) -> 1416 + 1416 + 168 */
    {
        uint8_t key[32] = {9}, hdr[12] = {0x80, 0x60, 0x00, 0x05, 0, 0, 0x01, 0x00, 1, 2, 3, 4}, pcm[3000], back[1500];
        for (size_t i = 0; i < sizeof pcm; i++) pcm[i] = (uint8_t)(i * 5);
        static sink s; memset(&s, 0, sizeof s); s.fail_at = -1;
        uint64_t ctr = 7; size_t ol, got = 0; uint8_t all[3000];
        CHECK(audio_mic_send(key, hdr, pcm, sizeof pcm, 4, &ctr, sink_emit, &s) == 3 && ctr == 10);
        CHECK(s.n[0] == 12 + 1416 + 24 && s.n[1] == 12 + 1416 + 24 && s.n[2] == 12 + 168 + 24);
        for (int i = 0; i < 3; i++) {
            CHECK(audio_pkt_open(key, s.pk[i], s.n[i], back, sizeof back, &ol) == AUDIO_OK);
            memcpy(all + got, back + 12, ol - 12); got += ol - 12;
            CHECK(back[2] == 0 && back[3] == 5 + i);                              /* sequence +1 per datagram */
        }
        CHECK(got == 3000 && !memcmp(all, pcm, 3000));
        CHECK(s.pk[1][6] == 0x02 && s.pk[1][7] == 0x62);                          /* timestamp +354 frames: 0x100 + 0x162 = 0x262 */
        CHECK(hdr[3] == 8 && hdr[6] == 0x03 && hdr[7] == 0xee);                   /* running header: seq 8, ts 0x100 + 750 = 0x3ee */
        memset(&s, 0, sizeof s); s.fail_at = 0; ctr = 0;
        CHECK(audio_mic_send(key, hdr, pcm, 8, 4, &ctr, sink_emit, &s) == -77 && ctr == 1);   /* failed send still used a nonce */
        CHECK(audio_mic_send(key, hdr, pcm, 7, 4, &ctr, sink_emit, &s) == AUDIO_E_SHORT);      /* not whole frames */
    }
    /* known answer from the independent oracle (xcertplay/PlayPort layout): second frame, counter 1, byte 5 non-zero */
    {
        screen_dir rx; screen_dir_init(&rx, W_DS_OUT); rx.counter = 1;
        uint8_t back[128]; size_t bl; unsigned op;
        CHECK(screen_record_open(&rx, W_SC_REC, sizeof W_SC_REC, back, sizeof back, &bl, &op) == SCREEN_OK && op == 0 && bl == sizeof W_SC_PAYLOAD && !memcmp(back, W_SC_PAYLOAD, bl));
        screen_dir tx; screen_dir_init(&tx, W_DS_OUT); tx.counter = 1; uint8_t re[256];
        CHECK(screen_record_seal(&tx, W_SC_REC, W_SC_PAYLOAD, sizeof W_SC_PAYLOAD, re, sizeof re) == (int)sizeof W_SC_REC && !memcmp(re, W_SC_REC, sizeof W_SC_REC));
        screen_dir_init(&rx, W_DS_OUT);                                           /* counter 0 = wrong nonce */
        CHECK(screen_record_open(&rx, W_SC_REC, sizeof W_SC_REC, back, sizeof back, &bl, &op) == SCREEN_E_TAG);
    }
    /* streamConnectionID */
    {
        stream_id_hist h; stream_id_init(&h);
        CHECK(stream_id_accept(&h, 0) == STREAM_ID_ZERO);
        CHECK(stream_id_accept(&h, 77) == STREAM_ID_OK && stream_id_accept(&h, 77) == STREAM_ID_REUSED);
        for (uint64_t i = 1000; i < 1000 + STREAM_ID_HISTORY - 2; i++) CHECK(stream_id_accept(&h, i) == STREAM_ID_OK);
        CHECK(stream_id_accept(&h, 77) == STREAM_ID_REUSED);                      /* never pushed out of the history (B-R3) */
        CHECK(stream_id_accept(&h, 1031) == STREAM_ID_REUSED);
        CHECK(stream_id_accept_seed(&h, 0) == STREAM_ID_OK && stream_id_accept_seed(&h, 0) == STREAM_ID_REUSED);   /* a seed of 0, once */
        CHECK(stream_id_accept(&h, 5) == STREAM_ID_FULL && stream_id_accept(&h, 77) == STREAM_ID_REUSED);         /* full: refused */
        CHECK(stream_id_accept_seed(&h, 1000) == STREAM_ID_REUSED);              /* seed and streamConnectionID share the keys */
    }
}

int main(void)
{
    if (pcrypto_init() != 0) { puts("libsodium init failed"); return 2; }
    test_tlv(); test_kat(); test_bn_srp(); test_selfinterop(); test_refs(); test_stage5();
    printf("pairing: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
