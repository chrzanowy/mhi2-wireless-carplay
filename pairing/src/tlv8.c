/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "tlv8.h"
#include <string.h>

void tlv_w_init(tlv_w *w, uint8_t *buf, size_t cap) { w->buf = buf; w->cap = cap; w->len = 0; w->overflow = 0; }

int tlv_put(tlv_w *w, uint8_t type, const void *val, size_t n)
{
    const uint8_t *p = val;
    size_t first = 1;
    while (n > 0 || first) {
        size_t c = n > 255 ? 255 : n;
        if (w->overflow || w->len + 2 + c > w->cap) { w->overflow = 1; return -1; }
        w->buf[w->len++] = type; w->buf[w->len++] = (uint8_t)c;
        if (c) memcpy(w->buf + w->len, p, c);
        w->len += c; p += c; n -= c; first = 0;
        if (c < 255) break;                  /* a value of exactly 255*k bytes ends without an empty item */
    }
    return 0;
}
int tlv_put_u8(tlv_w *w, uint8_t type, uint8_t v) { return tlv_put(w, type, &v, 1); }

int tlv_valid(const uint8_t *in, size_t inlen)
{
    size_t i = 0;
    while (i < inlen) { if (i + 2 > inlen) return 0; i += 2 + (size_t)in[i + 1]; }
    return i == inlen;
}
int tlv_get(const uint8_t *in, size_t inlen, uint8_t type, uint8_t *out, size_t cap, size_t *outlen)
{
    if (!tlv_valid(in, inlen)) return -2;
    size_t i = 0, total = 0; int found = 0;
    while (i < inlen) {
        uint8_t t = in[i], l = in[i + 1];
        if (t == type) {
            if (total + l > cap) return -3;
            if (l) memcpy(out + total, in + i + 2, l);
            total += l; found = 1;
            i += 2 + (size_t)l;
            /* continue only while the next item has the same type (fragments) */
            if (!(i < inlen && in[i] == type && l == 255)) break;
            continue;
        }
        if (found) break;
        i += 2 + (size_t)l;
    }
    if (!found) return -1;
    if (outlen) *outlen = total;
    return 0;
}
