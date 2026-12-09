/* SPDX-License-Identifier: GPL-3.0-or-later
 * iAP2 control-session messages. See iap2_msg.h. */
#include "iap2_msg.h"

#include <string.h>

int iap2_msg_parse(const uint8_t *b, size_t len, iap2_msg_view *out)
{
    size_t total;
    if (len < IAP2_MSG_HDR || b[0] != 0x40 || b[1] != 0x40)
        return -1;
    total = (size_t)((b[2] << 8) | b[3]);
    if (total != len)
        return -1;
    out->id = (uint16_t)((b[4] << 8) | b[5]);
    out->params = b + IAP2_MSG_HDR;
    out->params_len = len - IAP2_MSG_HDR;
    return 0;
}

int iap2_param_next(const uint8_t **cur, const uint8_t *end, iap2_param *out)
{
    const uint8_t *p = *cur;
    size_t n;
    if (p == end)
        return 0;
    if (end - p < IAP2_PARAM_HDR)
        return -1;
    n = (size_t)((p[0] << 8) | p[1]);
    if (n < IAP2_PARAM_HDR || n > (size_t)(end - p))
        return -1;
    out->id = (uint16_t)((p[2] << 8) | p[3]);
    out->data = p + IAP2_PARAM_HDR;
    out->len = n - IAP2_PARAM_HDR;
    *cur = p + n;
    return 1;
}

int iap2_param_find(const uint8_t *buf, size_t len, uint16_t id, iap2_param *out)
{
    const uint8_t *cur = buf, *end = buf + len;
    int r;
    while ((r = iap2_param_next(&cur, end, out)) > 0)
        if (out->id == id)
            return 1;
    return r;
}

int iap2_param_u8(const iap2_param *p, uint8_t *v)
{
    if (p->len != 1)
        return -1;
    *v = p->data[0];
    return 0;
}

int iap2_param_u16(const iap2_param *p, uint16_t *v)
{
    if (p->len != 2)
        return -1;
    *v = (uint16_t)((p->data[0] << 8) | p->data[1]);
    return 0;
}

int iap2_param_u32(const iap2_param *p, uint32_t *v)
{
    if (p->len != 4)
        return -1;
    *v = ((uint32_t)p->data[0] << 24) | ((uint32_t)p->data[1] << 16) | ((uint32_t)p->data[2] << 8) | p->data[3];
    return 0;
}

int iap2_param_str(const iap2_param *p, char *out, size_t cap)
{
    size_t n = p->len;
    if (n && p->data[n - 1] == 0)
        n--;
    if (n + 1 > cap)
        return -1;
    memcpy(out, p->data, n);
    out[n] = 0;
    return 0;
}

/* ---- writer ---- */

void iap2_wr_init(iap2_wr *w, uint8_t *buf, size_t cap)
{
    memset(w, 0, sizeof *w);
    w->buf = buf;
    w->cap = cap;
}

static uint8_t *wr_room(iap2_wr *w, size_t n)
{
    uint8_t *p;
    if (w->err || w->cap - w->len < n) {
        w->err = 1;
        return NULL;
    }
    p = w->buf + w->len;
    w->len += n;
    return p;
}

static void put16(uint8_t *p, size_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void iap2_wr_msg_begin(iap2_wr *w, uint16_t id)
{
    uint8_t *p;
    if (w->in_msg) {
        w->err = 1;
        return;
    }
    w->msg_start = w->len;
    w->in_msg = 1;
    p = wr_room(w, IAP2_MSG_HDR);
    if (!p)
        return;
    put16(p, IAP2_MSG_SOM);
    put16(p + 2, 0);
    put16(p + 4, id);
}

void iap2_wr_param(iap2_wr *w, uint16_t id, const void *data, size_t len)
{
    uint8_t *p;
    if (!w->in_msg || len + IAP2_PARAM_HDR > 0xFFFF) {
        w->err = 1;
        return;
    }
    p = wr_room(w, IAP2_PARAM_HDR + len);
    if (!p)
        return;
    put16(p, IAP2_PARAM_HDR + len);
    put16(p + 2, id);
    if (len)
        memcpy(p + IAP2_PARAM_HDR, data, len);
}

void iap2_wr_param_none(iap2_wr *w, uint16_t id) { iap2_wr_param(w, id, NULL, 0); }
void iap2_wr_param_u8(iap2_wr *w, uint16_t id, uint8_t v) { iap2_wr_param(w, id, &v, 1); }

void iap2_wr_param_u16(iap2_wr *w, uint16_t id, uint16_t v)
{
    uint8_t b[2];
    put16(b, v);
    iap2_wr_param(w, id, b, 2);
}

void iap2_wr_param_u32(iap2_wr *w, uint16_t id, uint32_t v)
{
    uint8_t b[4];
    put16(b, v >> 16);
    put16(b + 2, v & 0xFFFF);
    iap2_wr_param(w, id, b, 4);
}

void iap2_wr_param_str(iap2_wr *w, uint16_t id, const char *s) { iap2_wr_param(w, id, s, strlen(s) + 1); }

void iap2_wr_group_begin(iap2_wr *w, uint16_t id)
{
    uint8_t *p;
    if (!w->in_msg || w->depth >= IAP2_MAX_NEST) {
        w->err = 1;
        return;
    }
    w->group_start[w->depth] = w->len;
    p = wr_room(w, IAP2_PARAM_HDR);
    if (!p)
        return;
    put16(p, IAP2_PARAM_HDR);
    put16(p + 2, id);
    w->depth++;
}

void iap2_wr_group_end(iap2_wr *w)
{
    size_t start, n;
    if (w->err)
        return;
    if (w->depth <= 0) {
        w->err = 1;
        return;
    }
    start = w->group_start[--w->depth];
    n = w->len - start;
    if (n > 0xFFFF) {
        w->err = 1;
        return;
    }
    put16(w->buf + start, n);
}

int iap2_wr_msg_end(iap2_wr *w)
{
    size_t n;
    if (w->err || !w->in_msg || w->depth != 0)
        return -1;
    n = w->len - w->msg_start;
    if (n > 0xFFFF)
        return -1;
    put16(w->buf + w->msg_start + 2, n);
    w->in_msg = 0;
    return (int)n;
}
