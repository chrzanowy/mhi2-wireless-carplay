/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "screen.h"
#include "pcrypto.h"
#include <string.h>

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void nonce(uint8_t n[12], uint64_t c) { memset(n, 0, 4); for (int i = 0; i < 8; i++) n[4 + i] = (uint8_t)(c >> (8 * i)); }

void screen_dir_init(screen_dir *d, const uint8_t key[32]) { memcpy(d->key, key, 32); d->counter = 0; }

int screen_record_len(const uint8_t *buf, size_t avail, size_t *total)
{
    if (avail < SCREEN_HDR) return SCREEN_NEED_MORE;
    uint32_t body = rd32(buf);
    if (body > SCREEN_MAX_BODY) return SCREEN_E_LEN;
    *total = SCREEN_HDR + (size_t)body;
    return SCREEN_OK;
}

int screen_record_open(screen_dir *d, const uint8_t *rec, size_t n, uint8_t *body_out, size_t cap, size_t *bodylen, unsigned *opcode)
{
    size_t total;
    int r = screen_record_len(rec, n, &total);
    if (r != SCREEN_OK) return r == SCREEN_NEED_MORE ? SCREEN_E_LEN : r;
    if (total != n) return SCREEN_E_LEN;
    size_t body = n - SCREEN_HDR;
    *opcode = rec[4];
    if (*opcode > SCREEN_OP_KEEPALIVE) return SCREEN_E_OPCODE;  /* unknown: sealed or not is unknown, the nonce would desync */
    if (*opcode == SCREEN_OP_FRAME && body < SCREEN_TAG)        /* a frame always carries a tag: a shorter one is not authentic */
        return SCREEN_E_LEN;
    if (*opcode != SCREEN_OP_FRAME) {                           /* clear: config/keep-alive */
        if (cap < body) return SCREEN_E_SPACE;
        memcpy(body_out, rec + SCREEN_HDR, body); *bodylen = body;
        return SCREEN_OK;
    }
    size_t ct = body - SCREEN_TAG;
    if (cap < ct) return SCREEN_E_SPACE;
    uint8_t nc[12]; nonce(nc, d->counter);
    if (aead_open(d->key, nc, rec, SCREEN_HDR, rec + SCREEN_HDR, ct, rec + SCREEN_HDR + ct, body_out) != 0) return SCREEN_E_TAG;
    d->counter++;
    *bodylen = ct;
    return SCREEN_OK;
}

int screen_record_seal(screen_dir *d, const uint8_t hdr[SCREEN_HDR], const uint8_t *body, size_t len, uint8_t *out, size_t cap)
{
    unsigned op = hdr[4];
    size_t wire = len + (op == SCREEN_OP_FRAME ? SCREEN_TAG : 0);
    if (wire > SCREEN_MAX_BODY) return SCREEN_E_LEN;
    if (cap < SCREEN_HDR + wire) return SCREEN_E_SPACE;
    memcpy(out, hdr, SCREEN_HDR);
    for (int i = 0; i < 4; i++) out[i] = (uint8_t)(wire >> (8 * i));
    if (op != SCREEN_OP_FRAME) { memcpy(out + SCREEN_HDR, body, len); return (int)(SCREEN_HDR + wire); }
    uint8_t nc[12]; nonce(nc, d->counter);
    aead_seal(d->key, nc, out, SCREEN_HDR, body, len, out + SCREEN_HDR, out + SCREEN_HDR + len);
    d->counter++;
    return (int)(SCREEN_HDR + wire);
}

void stream_id_init(stream_id_hist *h) { memset(h, 0, sizeof *h); }

int stream_id_accept_seed(stream_id_hist *h, uint64_t id)
{
    for (unsigned i = 0; i < h->n; i++) if (h->ids[i] == id) return STREAM_ID_REUSED;
    if (h->n >= STREAM_ID_HISTORY) return STREAM_ID_FULL;   /* never forget an id: a reuse could not be seen any more */
    h->ids[h->n++] = id;
    h->next = h->n % STREAM_ID_HISTORY;
    return STREAM_ID_OK;
}

int stream_id_accept(stream_id_hist *h, uint64_t id)
{
    if (id == 0) return STREAM_ID_ZERO;
    return stream_id_accept_seed(h, id);
}
