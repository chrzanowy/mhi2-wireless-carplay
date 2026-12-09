/* SPDX-License-Identifier: GPL-3.0-or-later
 * MFi coprocessor sequences. See mfi_signer.h. */
#include "mfi_signer.h"

#include <string.h>

#include "wlcp_log.h"

void mfi_default_params(mfi_params *p)
{
    p->retries = 3;
    p->budget_ms = 4000;
    p->txn_ms = 2000;
    p->retry_gap_ms = 5;
    p->lock_ms = 1000;
}

void mfi_signer_init(mfi_signer *s, const mfi_dev *dev, const mfi_params *p)
{
    memset(s, 0, sizeof *s);
    s->dev = *dev;
    s->prm = *p;
}

iap2_signer mfi_signer_iface(mfi_signer *s)
{
    iap2_signer i;
    i.ctx = s;
    i.get_certificate = mfi_get_certificate;
    i.sign = mfi_sign;
    return i;
}

static int due(uint32_t now, uint32_t deadline) { return (int32_t)(now - deadline) >= 0; }

/* the earlier of two wrap-safe times */
static uint32_t earlier(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0 ? a : b; }

/* tell the device how long its next operation may block: what is left until end, at least MFI_OP_MIN_MS */
static void arm(mfi_signer *s, uint32_t end)
{
    int32_t left;
    if (!s->dev.limit_ms)
        return;
    left = (int32_t)(end - s->dev.now_ms(s->dev.ctx));
    s->dev.limit_ms(s->dev.ctx, left < MFI_OP_MIN_MS ? MFI_OP_MIN_MS : (unsigned)left);
}

static void unlock_dev(mfi_signer *s)
{
    if (s->dev.limit_ms)
        s->dev.limit_ms(s->dev.ctx, MFI_UNLOCK_MS);
    s->dev.unlock(s->dev.ctx);
}

/* One register transaction, repeated every retry_gap_ms until txn_ms or the end of the running call's budget, whichever comes
 * first (a busy chip NACKs; this loop is what waits). */
static int txn(mfi_signer *s, int is_write, uint8_t reg, uint8_t *buf, size_t len)
{
    uint32_t end = s->dev.now_ms(s->dev.ctx) + s->prm.txn_ms;
    if (s->budget_on)
        end = earlier(end, s->budget_end);
    unsigned tries = 0;
    for (;;) {
        int r;
        arm(s, end);
        r = is_write ? s->dev.write(s->dev.ctx, reg, buf, len) : s->dev.read(s->dev.ctx, reg, buf, len);
        tries++;
        if (r == 0) {
            if (tries > 1)
                wlcp_log(WL_DEBUG, "mfi: reg 0x%02x %s ok after %u attempts", reg, is_write ? "write" : "read", tries);
            return MFI_OK;
        }
        if (due(s->dev.now_ms(s->dev.ctx), end)) {
            wlcp_log(WL_WARN, "mfi: reg 0x%02x %s failed after %u attempts", reg, is_write ? "write" : "read", tries);
            return MFI_E_IO;
        }
        s->dev.sleep_ms(s->dev.ctx, s->prm.retry_gap_ms);
    }
}

static int rd(mfi_signer *s, uint8_t reg, uint8_t *buf, size_t len) { return txn(s, 0, reg, buf, len); }
static int wr(mfi_signer *s, uint8_t reg, const uint8_t *d, size_t len) { return txn(s, 1, reg, (uint8_t *)(uintptr_t)d, len); }

/* big read in 128-byte chunks, register incremented per chunk (cert pages 0x31.., libairplay read helper) */
static int rd_paged(mfi_signer *s, uint8_t reg, uint8_t *buf, size_t len)
{
    while (len) {
        size_t n = len > MFI_PAGE ? MFI_PAGE : len;
        int r = rd(s, reg, buf, n);
        if (r)
            return r;
        buf += n;
        len -= n;
        reg++;
    }
    return MFI_OK;
}

static int take_lock(mfi_signer *s)
{
    uint32_t end = s->dev.now_ms(s->dev.ctx) + s->prm.lock_ms;
    if (s->budget_on)
        end = earlier(end, s->budget_end);
    for (;;) {
        arm(s, end);
        if (s->dev.lock(s->dev.ctx) == 0)
            return MFI_OK;
        if (due(s->dev.now_ms(s->dev.ctx), end)) {
            wlcp_log(WL_WARN, "mfi: bus lock not obtained");
            return MFI_E_LOCK;
        }
        s->dev.sleep_ms(s->dev.ctx, 20);
    }
}

/* chip generation check, inside the lock: device version 1,2,3,5 and protocol major 2 (anything else is refused) */
static int check_chip(mfi_signer *s)
{
    uint8_t v[4];
    int r = rd(s, MFI_REG_VERSION, v, 4);
    if (r)
        return r;
    if (!(v[0] == 1 || v[0] == 2 || v[0] == 3 || v[0] == 5) || v[2] != 2) {
        wlcp_log(WL_ERROR, "mfi: unsupported coprocessor (device version %u, protocol %u.%u)", v[0], v[2], v[3]);
        return MFI_E_PROTO;
    }
    wlcp_log(WL_DEBUG, "mfi: chip device version %u firmware %u protocol %u.%u", v[0], v[1], v[2], v[3]);
    return MFI_OK;
}

static int read_cert_locked(mfi_signer *s)
{
    uint8_t l[2];
    size_t n;
    int r = check_chip(s);
    if (r)
        return r;
    if ((r = rd(s, MFI_REG_CERT_LEN, l, 2)))
        return r;
    n = (size_t)((l[0] << 8) | l[1]);
    if (n == 0 || n > MFI_CERT_MAX) {
        wlcp_log(WL_ERROR, "mfi: certificate length %u out of range", (unsigned)n);
        return MFI_E_LEN;
    }
    if ((r = rd_paged(s, MFI_REG_CERT_DATA, s->cert, n)))
        return r;
    s->cert_len = n;
    s->n_cert_read++;
    return MFI_OK;
}

static int sign_locked(mfi_signer *s, const uint8_t *ch, uint8_t *sig, size_t *slen)
{
    uint8_t buf[2 + 20], st, l[2], one = 1;
    size_t n;
    int r = check_chip(s);
    if (r)
        return r;
    buf[0] = 0;
    buf[1] = 20;
    memcpy(buf + 2, ch, 20);
    if ((r = wr(s, MFI_REG_CHALLENGE, buf, sizeof buf)) || (r = wr(s, MFI_REG_CONTROL, &one, 1)))
        return r;
    /* the status read is retried by txn() while the chip NACKs (busy computing) */
    if ((r = rd(s, MFI_REG_CONTROL, &st, 1)))
        return r;
    if (st & 0x80) {
        uint8_t e = 0;
        if (rd(s, MFI_REG_ERROR, &e, 1) == 0)
            wlcp_log(WL_ERROR, "mfi: chip reports error, status 0x%02x error register 0x%02x", st, e);
        else
            wlcp_log(WL_ERROR, "mfi: chip reports error, status 0x%02x", st);
        return MFI_E_CHIP;
    }
    if ((r = rd(s, MFI_REG_SIG_LEN, l, 2)))
        return r;
    n = (size_t)((l[0] << 8) | l[1]);
    if (n == 0 || n > MFI_SIG_MAX) {
        wlcp_log(WL_ERROR, "mfi: signature length %u out of range", (unsigned)n);
        return MFI_E_LEN;
    }
    if ((r = rd(s, MFI_REG_SIG_DATA, sig, n)))
        return r;
    *slen = n;
    return MFI_OK;
}

/* run one whole locked sequence with retries inside the time budget */
static int run(mfi_signer *s, const char *what, int (*fn)(mfi_signer *, const uint8_t *, uint8_t *, size_t *), const uint8_t *ch,
               uint8_t *out, size_t *outlen)
{
    uint32_t end = s->dev.now_ms(s->dev.ctx) + s->prm.budget_ms;
    unsigned attempt;
    int r = MFI_E_IO;
    s->budget_end = end;
    s->budget_on = 1;
    for (attempt = 1; attempt <= s->prm.retries; attempt++) {
        r = take_lock(s);
        if (r == MFI_OK) {
            r = fn(s, ch, out, outlen);
            unlock_dev(s);
        }
        if (r == MFI_OK) {
            s->budget_on = 0;
            return MFI_OK;
        }
        if (r == MFI_E_PROTO || r == MFI_E_ARG) /* retrying cannot help */
            break;
        if (attempt == s->prm.retries || due(s->dev.now_ms(s->dev.ctx), end))
            break;
        if ((int32_t)(end - s->dev.now_ms(s->dev.ctx)) <= 100) /* no time left for the pause and another attempt */
            break;
        s->n_retry++;
        wlcp_log(WL_WARN, "mfi: %s failed (error %d), retry %u of %u", what, r, attempt, s->prm.retries - 1);
        s->dev.sleep_ms(s->dev.ctx, 100);
    }
    s->budget_on = 0;
    s->n_fail++;
    wlcp_log(WL_ERROR, "mfi: %s gave up (error %d)", what, r);
    return r;
}

static int cert_fn(mfi_signer *s, const uint8_t *ch, uint8_t *out, size_t *outlen)
{
    int r;
    (void)ch;
    (void)out;
    (void)outlen;
    r = read_cert_locked(s);
    return r;
}

int mfi_get_certificate(void *ctx, uint8_t *buf, size_t cap, size_t *len)
{
    mfi_signer *s = ctx;
    if (s->cert_len == 0) { /* cached after the first good read, as libairplay does */
        size_t dummy = 0;
        if (run(s, "certificate read", cert_fn, NULL, NULL, &dummy))
            return -1;
    }
    if (s->cert_len > cap)
        return -1;
    memcpy(buf, s->cert, s->cert_len);
    *len = s->cert_len;
    return 0;
}

static int sign_fn(mfi_signer *s, const uint8_t *ch, uint8_t *out, size_t *outlen) { return sign_locked(s, ch, out, outlen); }

int mfi_sign(void *ctx, const uint8_t *challenge, size_t clen, uint8_t *sig, size_t cap, size_t *slen)
{
    mfi_signer *s = ctx;
    uint8_t tmp[MFI_SIG_MAX];
    size_t n = 0;
    if (clen != 20) { /* the chip generation of this unit signs exactly 20 bytes (libairplay refuses anything else) */
        wlcp_log(WL_ERROR, "mfi: challenge length %u, expected 20", (unsigned)clen);
        return -1;
    }
    if (run(s, "signature", sign_fn, challenge, tmp, &n))
        return -1;
    if (n > cap)
        return -1;
    memcpy(sig, tmp, n);
    *slen = n;
    s->n_sign++;
    return 0;
}
