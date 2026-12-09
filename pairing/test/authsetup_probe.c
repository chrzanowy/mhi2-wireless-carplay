/* SPDX-License-Identifier: GPL-3.0-or-later
 * Controller side of /auth-setup (MFi-SAP layout, authsetup.h) for one probe of a receiver from a laptop:
 *   authsetup_probe HOST PORT OUTDIR     sends one POST /auth-setup with a fresh X25519 key, opens the answer and writes
 *                                        OUTDIR/cert.der, OUTDIR/sig.bin (decrypted), OUTDIR/digest-sha1.bin, OUTDIR/digest-sha256.bin
 *                                        and OUTDIR/summary.txt (sizes and status only)
 *   authsetup_probe --self-test          round trip against auth_setup_respond with a fake signer (no network)
 * The signature is checked outside this tool (verify_authsetup.sh, openssl): this file only does the key exchange and the
 * decryption. Nothing is sent but the one request; the answer contains no secret of the receiver (certificate is public). */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "../src/authsetup.h"
#include "../src/pcrypto.h"

typedef struct {
    uint8_t peer_pk[32];
    const uint8_t *cert;
    size_t cert_len;
    uint8_t sig[1024];
    size_t sig_len;
    uint8_t d1[20], d256[32];
} as_answer;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* Parses and decrypts a response body; 0 ok, negative = which field is wrong. */
static int as_open(const uint8_t sk[32], const uint8_t pk[32], const uint8_t *b, size_t n, as_answer *a)
{
    uint8_t shared[32], h[20], key[16], iv[16], buf[7 + 32];
    size_t cl, sl;
    const uint8_t *parts[2];
    size_t lens[2];
    if (n < 32 + 4)
        return -1;
    memcpy(a->peer_pk, b, 32);
    cl = be32(b + 32);
    if (cl == 0 || cl > n - 36 - 4)
        return -2;
    a->cert = b + 36;
    a->cert_len = cl;
    sl = be32(b + 36 + cl);
    if (sl == 0 || sl > sizeof a->sig || 36 + cl + 4 + sl != n)
        return -3;
    if (x25519_shared(shared, sk, a->peer_pk))
        return -4;
    memcpy(buf, "AES-KEY", 7);
    memcpy(buf + 7, shared, 32);
    sha1_buf(h, buf, 39);
    memcpy(key, h, 16);
    memcpy(buf, "AES-IV\0", 6);
    memcpy(buf + 6, shared, 32);
    sha1_buf(h, buf, 38);
    memcpy(iv, h, 16);
    aes128_ctr(key, iv, b + 36 + cl + 4, sl, a->sig);
    a->sig_len = sl;
    {   /* digest over the receiver's key, then ours */
        uint8_t cat[64];
        memcpy(cat, a->peer_pk, 32);
        memcpy(cat + 32, pk, 32);
        sha1_buf(a->d1, cat, 64);
        parts[0] = a->peer_pk;
        lens[0] = 32;
        parts[1] = pk;
        lens[1] = 32;
        sha256_buf(a->d256, parts, lens, 2);
    }
    memset(shared, 0, sizeof shared);
    return 0;
}

/* ---- self test: our own accessory side with a fake signer that "signs" by copying the digest ---- */
static const uint8_t FAKE_CERT[5] = {0x30, 0x03, 0x02, 0x01, 0x07};
static int f_cert(void *c, uint8_t *o, size_t cap, size_t *len)
{
    (void)c;
    if (cap < sizeof FAKE_CERT)
        return -1;
    memcpy(o, FAKE_CERT, sizeof FAKE_CERT);
    *len = sizeof FAKE_CERT;
    return 0;
}
static int f_sign(void *c, const uint8_t *d, size_t dl, uint8_t *s, size_t cap, size_t *sl)
{
    size_t i;
    (void)c;
    if (cap < 128)
        return -1;
    for (i = 0; i < 128; i++)
        s[i] = d[i % dl] ^ (uint8_t)i;
    *sl = 128;
    return 0;
}
static int f_major(void *c) { (void)c; return 2; }

static int self_test(void)
{
    auth_setup_signer sg = {NULL, f_cert, f_sign, f_major};
    uint8_t sk[32], pk[32], acc_sk[32], req[33], out[2048], expect[128];
    size_t olen, i;
    as_answer a;
    int fails = 0;
    random_fill(sk, 32);
    random_fill(acc_sk, 32);
    x25519_keypair_from(pk, sk);
    req[0] = 1;
    memcpy(req + 1, pk, 32);
    if (auth_setup_respond(&sg, acc_sk, req, sizeof req, out, sizeof out, &olen) != AUTHSETUP_OK) {
        puts("FAIL respond");
        return 1;
    }
    if (as_open(sk, pk, out, olen, &a)) {
        puts("FAIL open");
        return 1;
    }
    for (i = 0; i < 128; i++)
        expect[i] = a.d1[i % 20] ^ (uint8_t)i;
    fails += a.cert_len != sizeof FAKE_CERT || memcmp(a.cert, FAKE_CERT, sizeof FAKE_CERT);
    fails += a.sig_len != 128 || memcmp(a.sig, expect, 128);
    /* malformed answers are refused */
    fails += as_open(sk, pk, out, 20, &a) == 0;
    fails += as_open(sk, pk, out, olen - 1, &a) == 0;
    out[35] ^= 0x40; /* certificate length */
    fails += as_open(sk, pk, out, olen, &a) == 0;
    printf("authsetup_probe self-test: %s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}

/* ---- network ---- */
static int put_file(const char *dir, const char *name, const uint8_t *p, size_t n)
{
    char path[512];
    FILE *f;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    f = fopen(path, "wb");
    if (!f || fwrite(p, 1, n, f) != n) {
        if (f)
            fclose(f);
        return -1;
    }
    return fclose(f);
}

int main(int argc, char **argv)
{
    struct addrinfo hints, *ai = NULL;
    struct timeval tv = {8, 0};
    uint8_t sk[32], pk[32], body[33];
    static uint8_t resp[16384];
    char hdr[512], *p;
    size_t got = 0, hl, clen;
    int fd, status;
    as_answer a;
    FILE *s;
    char sp[512];

    if (pcrypto_init()) {
        fputs("crypto init failed\n", stderr);
        return 2;
    }
    if (argc == 2 && !strcmp(argv[1], "--self-test"))
        return self_test();
    if (argc != 4) {
        fputs("usage: authsetup_probe HOST PORT OUTDIR | --self-test\n", stderr);
        return 2;
    }
    random_fill(sk, 32);
    x25519_keypair_from(pk, sk);
    body[0] = 1;
    memcpy(body + 1, pk, 32);
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(argv[1], argv[2], &hints, &ai) || !ai) {
        fputs("address error\n", stderr);
        return 2;
    }
    fd = socket(ai->ai_family, SOCK_STREAM, 0);
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) || connect(fd, ai->ai_addr, ai->ai_addrlen)) {
        fprintf(stderr, "connect failed: %s\n", strerror(errno));
        return 3;
    }
    freeaddrinfo(ai);
    hl = (size_t)snprintf(hdr, sizeof hdr,
                          "POST /auth-setup RTSP/1.0\r\nCSeq: 1\r\nContent-Type: application/octet-stream\r\nContent-Length: 33\r\n"
                          "User-Agent: AirPlay/980.77.1\r\n\r\n");
    if (write(fd, hdr, hl) != (ssize_t)hl || write(fd, body, 33) != 33) {
        fputs("send failed\n", stderr);
        return 3;
    }
    for (;;) {
        ssize_t k;
        char *e;
        resp[got] = 0;
        e = strstr((char *)resp, "\r\n\r\n");
        if (e) {
            char *cl = strstr((char *)resp, "Content-Length:");
            if (!cl)
                cl = strstr((char *)resp, "content-length:");
            clen = cl ? (size_t)strtoul(cl + 15, NULL, 10) : 0;
            hl = (size_t)(e + 4 - (char *)resp);
            if (got >= hl + clen)
                break;
        }
        if (got >= sizeof resp - 1)
            break;
        k = read(fd, resp + got, sizeof resp - 1 - got);
        if (k <= 0)
            break;
        got += (size_t)k;
    }
    close(fd);
    resp[got] = 0;
    p = strstr((char *)resp, "\r\n\r\n");
    if (!p || sscanf((char *)resp, "%*s %d", &status) != 1) {
        fprintf(stderr, "no HTTP answer (%zu bytes)\n", got);
        return 4;
    }
    hl = (size_t)(p + 4 - (char *)resp);
    *p = 0;
    printf("status %d, body %zu bytes\n--- headers\n%s\n---\n", status, got - hl, (char *)resp);
    snprintf(sp, sizeof sp, "%s/summary.txt", argv[3]);
    s = fopen(sp, "w");
    if (!s)
        return 5;
    fprintf(s, "status %d\nbody %zu\n", status, got - hl);
    if (status != 200) {
        fclose(s);
        return 4;
    }
    status = as_open(sk, pk, resp + hl, got - hl, &a);
    memset(sk, 0, sizeof sk);
    if (status) {
        fprintf(s, "open failed %d\n", status);
        fclose(s);
        printf("answer layout not as expected (%d)\n", status);
        return 4;
    }
    fprintf(s, "receiver key 32\ncertificate %zu\nsignature %zu\n", a.cert_len, a.sig_len);
    fclose(s);
    if (put_file(argv[3], "cert.der", a.cert, a.cert_len) || put_file(argv[3], "sig.bin", a.sig, a.sig_len) ||
        put_file(argv[3], "digest-sha1.bin", a.d1, 20) || put_file(argv[3], "digest-sha256.bin", a.d256, 32))
        return 5;
    printf("certificate %zu bytes, signature %zu bytes: written to %s (check with verify_authsetup.sh)\n", a.cert_len, a.sig_len,
           argv[3]);
    return 0;
}
