/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame.h"
#include "pcrypto.h"
#include <string.h>

void frame_dir_init(frame_dir *d, const uint8_t key[32]) { memcpy(d->key, key, 32); d->counter = 0; d->max_plain = FRAME_MAX_PLAIN; }
void frame_dir_set_max(frame_dir *d, size_t m) { d->max_plain = m < 1 ? 1 : (m > FRAME_MAX_PLAIN ? FRAME_MAX_PLAIN : m); }
static void nonce_for(uint8_t n[12], uint64_t c)
{ memset(n, 0, 4); for (int i = 0; i < 8; i++) n[4 + i] = (uint8_t)(c >> (8 * i)); }

int frame_seal(frame_dir *d, const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    if (n > d->max_plain) return FRAME_BAD_LEN;
    if (cap < n + FRAME_OVERHEAD) return FRAME_SPACE;
    uint8_t nc[12]; nonce_for(nc, d->counter);
    out[0] = (uint8_t)n; out[1] = (uint8_t)(n >> 8);
    aead_seal(d->key, nc, out, 2, in, n, out + 2, out + 2 + n);
    d->counter++;
    return (int)(n + FRAME_OVERHEAD);
}
long frame_seal_stream(frame_dir *d, const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    size_t o = 0;
    do {
        size_t c = n > d->max_plain ? d->max_plain : n;
        int r = frame_seal(d, in, c, out + o, cap - o);
        if (r < 0) return r;
        o += (size_t)r; in += c; n -= c;
    } while (n > 0);
    return (long)o;
}
int frame_open(frame_dir *d, const uint8_t *buf, size_t avail, uint8_t *out, size_t cap, size_t *consumed, size_t *outlen)
{
    if (avail < 2) return FRAME_NEED_MORE;
    size_t n = (size_t)buf[0] | (size_t)buf[1] << 8;
    if (n > d->max_plain) return FRAME_BAD_LEN;
    if (avail < n + FRAME_OVERHEAD) return FRAME_NEED_MORE;
    if (cap < n) return FRAME_SPACE;
    uint8_t nc[12]; nonce_for(nc, d->counter);
    if (aead_open(d->key, nc, buf, 2, buf + 2, n, buf + 2 + n, out) != 0) return FRAME_BAD_TAG;
    d->counter++;
    *consumed = n + FRAME_OVERHEAD; *outlen = n;
    return FRAME_OK;
}
